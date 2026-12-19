"""Check the PLJ110 collection contract before transferring segment bytes to the shim."""
import hashlib
import json
import struct

BASE = 0xfffffff007004000
PAGE = 0x4000


def validate_collection(kernel, data, macho):
    report = json.loads(kernel.with_suffix('.json').read_text())
    if (report.get('candidate_written') is not True or report.get('mapping_complete') is not True
            or report.get('missing') != {} or report.get('stubbed') != {}
            or report['candidate_bytes'] != len(data)
            or report['candidate_sha256'] != hashlib.sha256(data).hexdigest()):
        raise ValueError('Expected the matching strict prelink report')
    if (macho['cputype'], macho['cpusub']) != (0x100000c, 2) or not macho['fixups']:
        raise ValueError('Missing arm64e collection fixups')
    segments = [s for s in macho['segs'] if s['vmsize']]
    if not segments or len(segments) > 128 or segments[0]['vmaddr'] != BASE:
        raise ValueError('Unexpected PLJ110 collection base or segment count')
    end = BASE
    for s in sorted(segments, key=lambda x: x['vmaddr']):
        addr, size = s['vmaddr'], s['vmsize']
        if (addr < end or (addr | size) % PAGE or s['fileoff'] != addr - BASE
                or s['filesize'] > size or s['fileoff'] + s['filesize'] > len(data)):
            raise ValueError('Invalid linear fileset mapping for ' + s['name'])
        end = addr + size
    entry = macho['entry']
    if not entry or entry % 4 or not any(s['name'] == '__TEXT_EXEC' and
            0 <= entry - s['vmaddr'] < s['filesize'] for s in segments):
        raise ValueError('Invalid fileset entry')
    fix, length = macho['fixups']
    if not length or not any(s['name'] == '__LINKEDIT' and s['fileoff'] <= fix and
            fix + length <= s['fileoff'] + s['filesize'] for s in segments):
        raise ValueError('Collection chains outside mapped linkedit')
    pos = 32
    count, commands = struct.unpack_from('<II', data, 16)
    found = 0
    for _ in range(count):
        cmd, size = struct.unpack_from('<II', data, pos)
        if size < 8 or pos + size > 32 + commands:
            raise ValueError('Malformed fileset load command')
        if cmd == 0x80000035:
            va, off, name = struct.unpack_from('<QQI', data, pos + 8)
            if name < 32 or name >= size or off + 32 > len(data) or va != BASE + off:
                raise ValueError('Invalid embedded Mach-O location')
            if data[pos + name:pos + size].split(b'\0', 1)[0] == b'com.apple.kernel':
                found += 1
                flags, = struct.unpack_from('<I', data, off + 24)
                if not flags & 0x80000000 or struct.unpack_from('<I', data, off + 32)[0] != 0x19:
                    raise ValueError('Kernel cannot discover its parent fileset')
                if struct.unpack_from('<Q', data, off + 56)[0] != va:
                    raise ValueError('Inconsistent kernel slide')
        pos += size
    if pos != 32 + commands or found != 1:
        raise ValueError('Expected exactly one embedded kernel')
