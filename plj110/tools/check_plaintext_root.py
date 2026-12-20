#!/usr/bin/env python3
"""Read-only Android preflight for an existing plaintext pinned-file root.
No pin changes, file allocation, raw writes, partition writes, flash or reboot.
Checks current mapping, pin, immutable, inode, extents and raw-image SHA256.
Explicit --metadata-only mode requires a dedicated mutable root; it checks
the same mapping guards and the current first64KiB HFS or APFS identity, but does not
verify root or external firmware payload hashes.
"""
import argparse
import json
from pathlib import Path
import shlex
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parent))
from ufs_root_manifest import load
from userdata_device import resolve_userdata


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--manifest',type=Path,required=True)
    ap.add_argument('--serial')
    ap.add_argument('--metadata-only',action='store_true',
                    help='mutable root only: retain all mapping/identity guards; read only the first64KiB root header and no firmware payload')
    args=ap.parse_args();raw=json.loads(args.manifest.read_text());m=load(args.manifest,native=raw.get('runtime')=='native-ufs-root')
    if args.metadata_only and not m.get('write_policy'):
        raise ValueError('--metadata-only requires a dedicated mutable-root contract; readonly roots still require full SHA256 verification')
    serial=args.serial
    if not serial:
        p=subprocess.run(['adb','devices'],check=True,capture_output=True,text=True)
        devices=[line.split()[0] for line in p.stdout.splitlines()[1:] if len(line.split())>=2 and line.split()[1]=='device']
        if len(devices)!=1:raise ValueError('expected one adb device; select --serial')
        serial=devices[0]
    def read(command,timeout=15):
        p=subprocess.run(['adb','-s',serial,'exec-out','su','-c',command],check=True,capture_output=True,timeout=timeout)
        return p.stdout.decode()
    if read('getprop ro.serialno').strip()!=m['device_serial']:raise ValueError('wrong device serial')
    path=m['device_file'];tool=str(Path(path).parent/'pinfile');quote=shlex.quote
    ios27 = m.get('root_kind') == 'apfs-container-24A446'
    if ios27:
        from ios27_root_manifest import provisioned_pinfile, capture, apfs_container
        tool = provisioned_pinfile(m)
    stat=read('stat -c "%i %s" '+quote(path)).split()
    if [int(x) for x in stat]!=[m['inode'],m['bytes']]:raise ValueError('inode or size changed')
    flags=read('lsattr '+quote(path)).split()[0]
    if 'i' not in flags:raise ValueError('immutable flag missing')
    if ': pinned (GC move failures 0)' not in read(quote(tool)+' status '+quote(path)):
        raise ValueError('file is no longer pinned or has GC move failures')
    table=json.loads(read(quote(tool)+' extents '+quote(path)+' --json'))
    if table!=m['android_extents']:raise ValueError('FIEMAP changed; stale manifest rejected')
    device=resolve_userdata(read,m)
    if m.get('log_policy'):
        log=m['log_policy'];logpath=log['device_file'];logtool=str(Path(logpath).parent/'pinfile')
        if list(map(int,read('stat -c "%i %s" '+quote(logpath)).split()))!=[log['inode'],log['bytes']]:
            raise ValueError('sidecar log inode/size changed')
        if 'i' not in read('lsattr '+quote(logpath)).split()[0] or ': pinned (GC move failures 0)' not in read(quote(logtool)+' status '+quote(logpath)):
            raise ValueError('sidecar log no longer pinned+immutable')
        if json.loads(read(quote(logtool)+' extents '+quote(logpath)+' --json'))!=log['android_extents']:
            raise ValueError('sidecar log map changed')
    if m.get('firmware_policy'):
        fw=m['firmware_policy'];fwpath=fw['device_file']
        if list(map(int,read('stat -c "%i %s" '+quote(fwpath)).split()))!=[fw['inode'],fw['bytes']]:
            raise ValueError('external firmware inode/size changed')
        if 'i' not in read('lsattr '+quote(fwpath)).split()[0] or ': pinned (GC move failures 0)' not in read(quote(tool)+' status '+quote(fwpath)):
            raise ValueError('external firmware no longer pinned+immutable')
        live=json.loads(read(quote(tool)+' extents '+quote(fwpath)+' --json'))
        if live!=fw['android_extents']:
            raise ValueError('external firmware FIEMAP changed')
        from ufs_manifest import extents
        if extents(live,m['partition_blocks'])['extents']!=fw['extents']:
            raise ValueError('external firmware raw map does not match FIEMAP')
        if args.metadata_only:
            print('EXTERNAL BBFW METADATA PREFLIGHT VERIFIED: separate pinned+immutable file, inode/size and live FIEMAP; payload not read and SHA256 NOT VERIFIED (--metadata-only).')
        else:
            report=read(quote(tool)+' rawhash '+quote(fwpath)+' '+quote(device)+' '+str(fw['payload_bytes']),120)
            if not any(line.startswith(fw['sha256']+'  ') and line.endswith('first '+str(fw['payload_bytes'])+' bytes') for line in report.splitlines()):
                raise ValueError('external firmware raw payload hash mismatch')
            print('EXTERNAL BBFW PREFLIGHT VERIFIED: separate pinned+immutable file, live FIEMAP and full payload SHA256; read-only.')
    if m.get('extension_policy'):
        ext=m['extension_policy'];extpath=ext['device_file']
        if list(map(int,read('stat -c "%i %s" '+quote(extpath)).split()))!=[ext['inode'],ext['bytes']]:
            raise ValueError('root extension inode/size changed')
        if 'i' not in read('lsattr '+quote(extpath)).split()[0] or ': pinned (GC move failures 0)' not in read(quote(tool)+' status '+quote(extpath)):
            raise ValueError('root extension no longer pinned+immutable')
        live=json.loads(read(quote(tool)+' extents '+quote(extpath)+' --json'))
        if live!=ext['android_extents']:
            raise ValueError('root extension FIEMAP changed')
        from ufs_manifest import extents
        if extents(live,m['partition_blocks'])['extents']!=ext['extents']:
            raise ValueError('root extension raw map does not match FIEMAP')
        print('ROOT EXTENSION PREFLIGHT VERIFIED: separate pinned+immutable file and live FIEMAP; read-only.')
    if m.get('write_policy'):
        # A writable HFS header changes at mount/sync; never compare against
        # the original full-image SHA after legitimate filesystem writes.
        toolcmd=quote(tool)+' rawreadat '+quote(path)+' '+quote(device)+' 0 65536 2>/dev/null'
        p=subprocess.run(['adb','-s',serial,'exec-out','su','-c',toolcmd],check=True,capture_output=True,timeout=40)
        header=p.stdout
        import struct
        if ios27:
            import uuid
            if len(header) != 65536:
                raise ValueError('short APFS header')
            size, identity = apfs_container(header)
            expected = m['bytes'] + m.get('extension_policy', {}).get('bytes', 0)
            if (size != expected or struct.unpack_from('<I', header, 36)[0] != 4096
                    or identity != uuid.UUID(m['root_apfs']['container_uuid']).bytes
                    or identity[:8].hex() != m['volume_uuid_hex']):
                raise ValueError('APFS container UUID or geometry mismatch')
            cryptex = m['apfs_policy']
            live = capture(serial, cryptex['device_file'], m['partition_blocks'], pinfile=tool)
            if any(live[k] != cryptex[k] for k in ('inode', 'bytes', 'android_extents', 'extents')):
                raise ValueError('SystemOS identity or FIEMAP changed')
            print('APFS root preflight verified: container UUID,', size, 'bytes, SystemOS mapping.')
            return
        if len(header)!=65536 or header[1024:1026] not in (b'H+',b'HX'):
            raise ValueError('invalid current mutable HFS header')
        fs=struct.unpack_from('>I',header,1064)[0]*struct.unpack_from('>I',header,1068)[0]
        # With an extension the HFS is the original size until plj110_rootgrow=1
        # runs hfs_extendfs, then the whole root+extension device.
        sizes={m['bytes']}|({m['bytes']+m['extension_policy']['bytes']} if m.get('extension_policy') else set())
        if header[1128:1136].hex()!=m['volume_uuid_hex'] or fs not in sizes:
            raise ValueError('mutable-root UUID or geometry changed')
        if m.get('extension_policy'):
            print('HFS size:',fs,'bytes','(grown)' if fs!=m['bytes'] else '(not grown yet)')
        print('MUTABLE ROOT PREFLIGHT VERIFIED: device, pin+immutable, inode/map/partition, protected extents and current HFS UUID/geometry.')
        if args.metadata_only:
            print('METADATA-ONLY MODE: root raw reads limited to first64KiB; root and external firmware payload SHA256 NOT VERIFIED.')
        print('Original full-image SHA is provisioning provenance; XNU filesystem writes may change content. No device writes performed.')
        return
    # Upstream pinfile additionally checks single slave/size, extent bounds and
    # all direct device-mapper holders before issuing this O_DIRECT raw read.
    report=read(quote(tool)+' rawhash '+quote(path)+' '+quote(device),max(40,m['bytes']//(16*1024**2)+60))
    if not any(line.startswith(m['sha256']+'  ') for line in report.splitlines()):raise ValueError('raw root SHA256 mismatch')
    print('ROOT PREFLIGHT VERIFIED: correct device, pinned + immutable, inode/extents unchanged, raw SHA256 matches.')
    print('Root is a plaintext image in reserved file blocks. This does not flash or reboot the device.')


if __name__=='__main__':main()
