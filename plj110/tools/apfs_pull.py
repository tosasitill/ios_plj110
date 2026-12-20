#!/usr/bin/env python3
"""Read-only, targeted file copy out of the PLJ110 APFS container (rd=plj110apfs).

The container is a pinned+immutable f2fs file whose blocks iOS writes raw, so
reads go through `pinfile rawreadat` exactly like pull_ios_logs.py does for the
HFS root. Only the blocks actually needed are read: the newest checkpoint
superblock, the container and volume object maps, the file-system B-tree nodes
on the lookup path, and the extents of the files asked for. Never streams the
whole container and never writes to the device.

  apfs_pull.py --manifest M [--volume Data] ls db/diagnostics
  apfs_pull.py --manifest M get db/diagnostics/timesync OUTDIR
  apfs_pull.py --manifest M get db/diagnostics OUTDIR --since 2026-11-28T13:40

Paths are relative to the volume root (the Data volume is /private/var on iOS).
Unencrypted volumes only; decmpfs-compressed files are reported and skipped.
"""
import argparse, datetime, json, os, struct, sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pull_ios_logs import Raw  # noqa: E402

BS = 4096
J_INODE, J_XATTR, J_EXTENT, J_DREC = 3, 4, 8, 9
OBJ_ID_MASK = (1 << 60) - 1


def u(fmt, b, o=0):
    return struct.unpack_from('<' + fmt, b, o)


class Container:
    def __init__(self, raw):
        self.raw, self.cache = raw, {}
        nx = self.block(0)
        if nx[32:36] != b'NXSB':
            raise ValueError('block 0 is not an APFS container superblock')
        desc_blocks, = u('I', nx, 104)
        desc_base, = u('Q', nx, 112)
        if desc_blocks & 0x80000000:
            raise ValueError('non-contiguous checkpoint descriptor area unsupported')
        # Newest valid superblock in the checkpoint descriptor ring.
        area = self.raw.read(desc_base * BS, desc_blocks * BS)
        best = nx
        for i in range(desc_blocks):
            b = area[i * BS:(i + 1) * BS]
            if b[32:36] == b'NXSB' and (u('I', b, 24)[0] & 0xffff) == 1 and \
                    self.checksum_ok(b) and u('Q', b, 16)[0] > u('Q', best, 16)[0]:
                best = b
        self.nx = best
        self.xid, = u('Q', best, 16)
        self.omap = self.omap_tree(u('Q', best, 160)[0])
        self.fs_oids = [o for o in u('100Q', best, 184) if o]

    @staticmethod
    def checksum_ok(b):
        # Fletcher-64 over the block after the checksum field.
        lo = hi = 0
        for (w,) in struct.iter_unpack('<I', b[8:]):
            lo = (lo + w) % 0xffffffff
            hi = (hi + lo) % 0xffffffff
        c1 = 0xffffffff - ((lo + hi) % 0xffffffff)
        c2 = 0xffffffff - ((lo + c1) % 0xffffffff)
        return u('Q', b, 0)[0] == (c2 << 32) | c1

    def block(self, paddr, count=1):
        if count == 1 and paddr in self.cache:
            return self.cache[paddr]
        data = self.raw.read(paddr * BS, count * BS)
        if count == 1:
            self.cache[paddr] = data
        return data

    def omap_tree(self, omap_paddr):
        b = self.block(omap_paddr)
        return u('Q', b, 48)[0]  # om_tree_oid (physical)

    def node(self, paddr):
        b = self.block(paddr)
        flags, level, nkeys = u('HHI', b, 32)
        toff, tlen = u('HH', b, 40)
        keys0 = 56 + tlen
        vend = BS - (40 if flags & 1 else 0)
        fixed = bool(flags & 4)
        entries = []
        for i in range(nkeys):
            if fixed:
                ko, vo = u('HH', b, 56 + toff + 4 * i)
                kl, vl = None, None
            else:
                ko, kl, vo, vl = u('HHHH', b, 56 + toff + 8 * i)
            entries.append((keys0 + ko, kl, vend - vo, vl))
        return b, level, entries

    def omap_lookup(self, tree, oid, xid=None):
        xid = self.xid if xid is None else xid
        paddr = tree
        while True:
            b, level, ents = self.node(paddr)
            best = None
            for ko, _, vo, _ in ents:
                k_oid, k_xid = u('QQ', b, ko)
                if (k_oid, k_xid) <= (oid, xid):
                    best = (ko, vo, k_oid, k_xid)
                else:
                    break
            if best is None:
                raise KeyError('oid %#x not in omap' % oid)
            ko, vo, k_oid, k_xid = best
            if level == 0:
                if k_oid != oid:
                    raise KeyError('oid %#x not in omap' % oid)
                flags, size, p = u('IIQ', b, vo)
                return p
            paddr, = u('Q', b, vo)


class Volume:
    def __init__(self, c, want):
        self.c = c
        for oid in c.fs_oids:
            sb = c.block(c.omap_lookup(c.omap, oid))
            if sb[32:36] != b'APSB':
                continue
            name = sb[704:704 + 256].split(b'\0')[0].decode(errors='replace')
            role, = u('H', sb, 964)
            if name == want or (want == 'Data' and role == 0x40):
                self.name, self.sb = name, sb
                break
        else:
            raise ValueError('volume %r not found' % want)
        fs_flags, = u('Q', self.sb, 264)
        if not fs_flags & 1:
            raise ValueError('volume %s is encrypted; unsupported' % self.name)
        self.omap = c.omap_tree(u('Q', self.sb, 128)[0])
        self.root = c.omap_lookup(self.omap, u('Q', self.sb, 136)[0])

    def records(self, obj_id, rtype):
        """All (key bytes, value bytes) for obj_id/rtype, by B-tree descent."""
        want = (obj_id, rtype)
        out = []

        def walk(paddr):
            b, level, ents = self.c.node(paddr)
            keys = []
            for ko, kl, vo, vl in ents:
                hdr, = u('Q', b, ko)
                keys.append(((hdr & OBJ_ID_MASK, hdr >> 60), ko, kl, vo, vl))
            if level == 0:
                for k, ko, kl, vo, vl in keys:
                    if k == want:
                        out.append((b[ko:ko + kl], b[vo:vo + vl]))
                return
            for i, (k, ko, kl, vo, vl) in enumerate(keys):
                nxt = keys[i + 1][0] if i + 1 < len(keys) else None
                if k > want:
                    break
                if nxt is not None and nxt < want:
                    continue
                child, = u('Q', b, vo)
                walk(self.c.omap_lookup(self.omap, child))
        walk(self.root)
        return out

    def children(self, dir_id):
        out = {}
        for k, v in self.records(dir_id, J_DREC):
            nl, = u('I', k, 8)
            name = k[12:12 + (nl & 0x3ff)].rstrip(b'\0').decode(errors='replace')
            fid, added, flags = u('QQH', v)
            out[name] = (fid, flags & 0xf)
        return out

    def inode(self, oid):
        recs = self.records(oid, J_INODE)
        if not recs:
            raise KeyError('inode %d missing' % oid)
        v = recs[0][1]
        parent, private = u('QQ', v)
        mtime, = u('Q', v, 24)
        bsd_flags, = u('I', v, 68)
        mode, = u('H', v, 80)
        size = 0
        if len(v) > 92:
            n, used = u('HH', v, 92)
            data = 96 + 4 * n
            for i in range(n):
                t, f, sz = u('BBH', v, 96 + 4 * i)
                if t == 8:  # INO_EXT_TYPE_DSTREAM
                    size, = u('Q', v, data)
                data += (sz + 7) & ~7
        compressed = bool(bsd_flags & 0x20)
        return {'private': private, 'mtime': mtime, 'mode': mode, 'size': size,
                'compressed': compressed}

    def lookup(self, path):
        oid = 2
        for part in [p for p in path.strip('/').split('/') if p]:
            kids = self.children(oid)
            if part not in kids:
                raise FileNotFoundError(path)
            oid = kids[part][0]
        return oid

    def read_file(self, ino, fh):
        exts = []
        for k, v in self.records(ino['private'], J_EXTENT):
            logical, = u('Q', k, 8)
            lf, phys = u('QQ', v)
            exts.append((logical, lf & ((1 << 56) - 1), phys))
        exts.sort()
        left = ino['size']
        pos = 0
        for logical, length, phys in exts:
            if left <= 0:
                break
            if logical > pos:  # sparse hole
                gap = min(logical - pos, left)
                fh.write(b'\0' * gap); left -= gap; pos += gap
            take = min(length, left)
            if phys == 0:
                fh.write(b'\0' * take)
            else:
                done = 0
                while done < take:
                    n = min(take - done, 8 << 20)
                    fh.write(self.c.raw.read(phys * BS + done, n))
                    done += n
            left -= take; pos += take
        if left > 0:
            fh.write(b'\0' * left)


def ts(ns):
    return datetime.datetime.fromtimestamp(ns / 1e9, datetime.timezone.utc)


def copy(vol, oid, dst, since, stats):
    ino = vol.inode(oid)
    if ino['mode'] & 0o170000 == 0o040000:
        dst.mkdir(parents=True, exist_ok=True)
        for name, (fid, kind) in sorted(vol.children(oid).items()):
            if kind in (4, 8):  # dir / regular
                copy(vol, fid, dst / name, since, stats)
        return
    if since and ts(ino['mtime']) < since:
        stats['skipped_old'] += 1
        return
    if ino['compressed']:
        print('skip (decmpfs):', dst, file=sys.stderr); stats['compressed'] += 1
        return
    with open(dst, 'wb') as fh:
        vol.read_file(ino, fh)
    stats['files'] += 1; stats['bytes'] += ino['size']
    print('%10d %s %s' % (ino['size'], ts(ino['mtime']).isoformat(timespec='seconds'), dst), flush=True)


def main():
    ap = argparse.ArgumentParser(usage=__doc__)
    ap.add_argument('--manifest', required=True)
    ap.add_argument('--serial')
    ap.add_argument('--volume', default='Data')
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('ls'); p.add_argument('path')
    p = sub.add_parser('get'); p.add_argument('path'); p.add_argument('out', type=Path)
    p.add_argument('--since', help='only files modified at/after this UTC time (YYYY-MM-DDTHH:MM)')
    a = ap.parse_args()
    m = json.loads(Path(a.manifest).read_text())
    # The iOS 27 root (System + Data volumes) is the top-level root image; apfs_policy has
    # held the read-only SystemOS cryptex since 2026-12-12. pinfile lives beside the
    # pinned firmware (provisioned_pinfile), not beside either image.
    from ios27_root_manifest import provisioned_pinfile
    pol = m['apfs_policy'] if a.volume == 'cryptex' else {'device_file': m['device_file'], 'bytes': m['bytes']}
    tmp = Path(a.manifest).with_name('.apfs-pull-manifest.json')
    tmp.write_text(json.dumps({'device_file': pol['device_file'], 'bytes': pol['bytes'],
                               'pinfile': provisioned_pinfile(m)}))
    raw = Raw(tmp, a.serial)
    c = Container(raw)
    vol = Volume(c, a.volume)
    print('container xid %d; volume %s' % (c.xid, vol.name), file=sys.stderr)
    oid = vol.lookup(a.path)
    if a.cmd == 'ls':
        for name, (fid, kind) in sorted(vol.children(oid).items()):
            ino = vol.inode(fid)
            print('%s %10d %s %s' % ('d' if kind == 4 else '-', ino['size'],
                                     ts(ino['mtime']).isoformat(timespec='seconds'), name))
    else:
        since = datetime.datetime.fromisoformat(a.since).replace(tzinfo=datetime.timezone.utc) if a.since else None
        stats = {'files': 0, 'bytes': 0, 'skipped_old': 0, 'compressed': 0}
        copy(vol, oid, a.out / Path(a.path).name, since, stats)
        print(json.dumps(stats), file=sys.stderr)
    print('raw reads %d' % raw.reads, file=sys.stderr)


if __name__ == '__main__':
    main()
