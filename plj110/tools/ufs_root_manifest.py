"""Validate and compile a read-only plaintext UFS root manifest into shim input."""
import json
from pathlib import Path


def validate(data, native=False):
    if data.get('schema')!='plj110-plaintext-root-v1' or data.get('lun')!=2:
        raise ValueError('expected PLJ110 plaintext root v1 on captured LUN2')
    size=data['bytes'];first=data['partition_first'];count=data['partition_blocks']
    limit=64*1024**3 if native else 0x8000000
    if type(size)!=int or not 0<size<=limit or size&0x3fff:
        raise ValueError('root must be 16KiB-aligned and at most 128MiB for legacy512 handoff')
    if type(first)!=int or type(count)!=int or first<=0 or count<=0 or first+count>2**64-1:
        raise ValueError('invalid userdata geometry')
    guid=bytes.fromhex(data['partition_guid_hex']);digest=bytes.fromhex(data['sha256'])
    if len(guid)!=16 or not any(guid) or len(digest)!=32:
        raise ValueError('invalid partition identity or SHA256')
    if native:
        if data.get('header_bytes')!=65536 or len(bytes.fromhex(data.get('header_sha256','')))!=32 or len(bytes.fromhex(data.get('volume_uuid_hex','')))!=8:
            raise ValueError('native root needs exact first64KiB hash and HFS volume UUID')
    runs=data['extents'];pos=0
    if not 0<len(runs)<=16384:raise ValueError('invalid extent count')
    for run in runs:
        f,p,n=(run[k] for k in ['file_block','partition_block','blocks'])
        if any(type(v)!=int for v in [f,p,n]) or f!=pos or p<0 or n<=0 or p>=count or n>count-p:
            raise ValueError('invalid extent bounds or gap')
        pos+=n
    if pos!=size//4096:raise ValueError('extent size mismatch')
    ordered=sorted(runs,key=lambda e:e['partition_block'])
    for a,b in zip(ordered,ordered[1:]):
        if a['partition_block']+a['blocks']>b['partition_block']:raise ValueError('overlapping physical extents')
    policy=data.get('write_policy')
    if policy is not None:
        if not native or policy.get('version')!=1 or policy.get('kind')!='dedicated-mutable-copy' or not policy.get('initial_content_verified'):
            raise ValueError('invalid dedicated writable-root contract')
        protected=policy.get('protected_extents',[])
        if not 1<=len(protected)<=32768:raise ValueError('writable root requires protected reservations')
        for e in protected:
            p,n=e['partition_block'],e['blocks']
            if type(p)!=int or type(n)!=int or p<0 or n<=0 or p>=count or n>count-p:
                raise ValueError('invalid protected reservation')
            for a in runs:
                if a['partition_block']<p+n and p<a['partition_block']+a['blocks']:
                    raise ValueError('writable map overlaps protected reservation')
    log=data.get('log_policy')
    if log is not None:
        if not native or not policy or log.get('version')!=1 or not log.get('immutable') or not log.get('pinned'):
            raise ValueError('invalid disk log contract')
        length=log.get('bytes',0);logruns=log.get('extents',[]);position=0
        if type(length)!=int or length<131072 or length>16777216 or length%4096 or not 1<=len(logruns)<=16:
            raise ValueError('invalid disk log size/extents')
        for a in logruns:
            f,p,n=(a[k] for k in ['file_block','partition_block','blocks'])
            if any(type(x)!=int for x in [f,p,n]) or f!=position or p<0 or n<=0 or p>=count or n>count-p:
                raise ValueError('invalid disk log extent')
            for b in runs+policy['protected_extents']:
                if p<b['partition_block']+b['blocks'] and b['partition_block']<p+n:
                    raise ValueError('disk log overlaps reserved root/extent')
            for b in logruns:
                if a is not b and p<b['partition_block']+b['blocks'] and b['partition_block']<p+n:
                    raise ValueError('disk log self-overlap')
            position+=n
        if position!=length//4096:raise ValueError('disk log map size mismatch')
    firmware=data.get('firmware_policy')
    if firmware is not None:
        if (not native or not policy or firmware.get('version')!=1 or
            firmware.get('kind')!='dedicated-readonly-bbfw' or
            firmware.get('pinned') is not True or firmware.get('immutable') is not True or
            firmware.get('initial_content_verified') is not True):
            raise ValueError('invalid external baseband firmware contract')
        length=firmware.get('bytes',0);payload=firmware.get('payload_bytes',0)
        if (type(length)!=int or not 4096<=length<=96*1024**2 or length%4096 or
            type(payload)!=int or not 16<=payload<=length or
            len(bytes.fromhex(firmware.get('sha256','')))!=32):
            raise ValueError('invalid external firmware size/hash')
        fwruns=firmware.get('extents',[]);position=0
        if not 1<=len(fwruns)<=256:raise ValueError('invalid external firmware extent count')
        reserved=runs+policy['protected_extents']+data.get('log_policy',{}).get('extents',[])
        for i,a in enumerate(fwruns):
            f,p,n=(a[k] for k in ['file_block','partition_block','blocks'])
            if any(type(x)!=int for x in [f,p,n]) or f!=position or p<0 or n<=0 or p>=count or n>count-p:
                raise ValueError('invalid external firmware extent')
            for b in reserved+fwruns[:i]:
                if p<b['partition_block']+b['blocks'] and b['partition_block']<p+n:
                    raise ValueError('external firmware overlaps root/plugin/log/reserved extent')
            position+=n
        if position!=length//4096:raise ValueError('external firmware map size mismatch')
    extension=data.get('extension_policy')
    if extension is not None:
        # 2026-11-10 (user approved +16 GiB): a second dedicated pinned+immutable
        # file appended after the root image. The kernel sees root||extension as
        # one device; HFS is grown into it by hfs_extendfs (plj110_rootgrow=1).
        if (not native or not policy or extension.get('version')!=1 or
            extension.get('kind')!='dedicated-root-extension' or
            extension.get('pinned') is not True or extension.get('immutable') is not True):
            raise ValueError('invalid root extension contract')
        length=extension.get('bytes',0);extruns=extension.get('extents',[]);position=0
        if type(length)!=int or length<=0 or length&0x3fff or size+length>limit:
            raise ValueError('invalid root extension size')
        if not 1<=len(extruns) or len(runs)+len(extruns)>16384:
            raise ValueError('invalid root extension extent count')
        reserved=(runs+policy['protected_extents']+data.get('log_policy',{}).get('extents',[])+
                  data.get('firmware_policy',{}).get('extents',[]))
        for i,a in enumerate(extruns):
            f,p,n=(a[k] for k in ['file_block','partition_block','blocks'])
            if any(type(x)!=int for x in [f,p,n]) or f!=position or p<0 or n<=0 or p>=count or n>count-p:
                raise ValueError('invalid root extension extent')
            for b in reserved+extruns[:i]:
                if p<b['partition_block']+b['blocks'] and b['partition_block']<p+n:
                    raise ValueError('root extension overlaps root/plugin/log/firmware/reserved extent')
            position+=n
        if position!=length//4096:raise ValueError('root extension map size mismatch')
    apfs=data.get('apfs_policy')
    if apfs is not None:
        # 2026-11-28: dedicated pinned+immutable APFS container file in
        # userdata, published by the kernel as its own block device
        # (plj110_apfs=1). Its extents go into plj110-ufs-protected-extents exactly.
        if (not native or not policy or apfs.get('version')!=1 or
            apfs.get('kind')!='dedicated-apfs-container' or
            apfs.get('pinned') is not True or apfs.get('immutable') is not True or
            apfs.get('initial_content_verified') is not True or
            len(bytes.fromhex(apfs.get('image_sha256','')))!=32):
            raise ValueError('invalid APFS container contract')
        length=apfs.get('bytes',0);aruns=apfs.get('extents',[]);position=0
        if type(length)!=int or not 64*1024**2<=length<=64*1024**3 or length%4096:
            raise ValueError('invalid APFS container size')
        if not 1<=len(aruns)<=8192:raise ValueError('invalid APFS container extent count')
        reserved=(runs+policy['protected_extents']+data.get('log_policy',{}).get('extents',[])+
                  data.get('firmware_policy',{}).get('extents',[])+data.get('extension_policy',{}).get('extents',[]))
        for i,a in enumerate(aruns):
            f,p,n=(a[k] for k in ['file_block','partition_block','blocks'])
            if any(type(x)!=int for x in [f,p,n]) or f!=position or p<0 or n<=0 or p>=count or n>count-p:
                raise ValueError('invalid APFS container extent')
            for b in reserved+aruns[:i]:
                if p<b['partition_block']+b['blocks'] and b['partition_block']<p+n:
                    raise ValueError('APFS container overlaps root/plugin/log/firmware/extension/reserved extent')
            position+=n
        if position!=length//4096:raise ValueError('APFS container map size mismatch')
    if policy and len(adt_protected(data))>32768:
        raise ValueError('combined protected extent count exceeds kernel limit')
    return data


def adt_protected(data):
    """plj110-ufs-protected-extents: root exclusions plus every dedicated window."""
    return (data['write_policy']['protected_extents']+data.get('log_policy',{}).get('extents',[])+
            data.get('firmware_policy',{}).get('extents',[])+data.get('apfs_policy',{}).get('extents',[]))


def device(data):
    """Kernel view of the root device: root image followed by its extension."""
    runs=[dict(e) for e in data['extents']];size=data['bytes']
    extension=data.get('extension_policy')
    if extension:
        base=size//4096
        runs+=[{'file_block':base+e['file_block'],'partition_block':e['partition_block'],'blocks':e['blocks']}
               for e in extension['extents']]
        size+=extension['bytes']
    return size,runs


def header(manifest, native=False):
    data=validate(manifest,native)
    # 173: the shim must see the same root||extension device as the ADT.
    total,runs=device(data)
    lines=['/* Generated frozen root identity; no keys, no storage-write authority. */',
           '#pragma once','#include "ufs_root.h"',
           '#define PLJ110_ROOT_BYTES %dUL'%total,
           '#define PLJ110_ROOT_MUTABLE %dU'%bool(data.get('write_policy')),
           '#define PLJ110_ROOT_LUN %dU'%data['lun'],
           '#define PLJ110_ROOT_PART_FIRST %dUL'%data['partition_first'],
           '#define PLJ110_ROOT_PART_BLOCKS %dUL'%data['partition_blocks'],
           'static const struct plj110u_extent plj110_root_extents[]={']
    for e in runs:lines.append(' {%dUL,%dUL,%dUL},'%(e['file_block'],e['partition_block'],e['blocks']))
    lines+=['};']
    for name,field in [('plj110_root_guid','partition_guid_hex'),('plj110_root_sha256','sha256')]:
        raw=bytes.fromhex(data[field]);lines.append('static const uint8_t %s[%d]={%s};'%(name,len(raw),','.join('0x%02x'%b for b in raw)))
    if native:
        for name,field in [('plj110_root_header_sha256','header_sha256'),('plj110_root_volume_uuid','volume_uuid_hex')]:
            raw=bytes.fromhex(data[field]);lines.append('static const uint8_t %s[%d]={%s};'%(name,len(raw),','.join('0x%02x'%b for b in raw)))
    return '\n'.join(lines)+'\n' 


def load(path, native=False):return validate(json.loads(Path(path).read_text()),native)

def add_native_adt(tree,manifest):
    import struct
    data=validate(manifest,True)
    total,runs=device(data)
    chosen=next(n for n in tree.children if n.prop('name')==b'chosen\0')
    props=[('plj110-ufs-native-ready',struct.pack('<6Q',1,0x16810000,0x5000,0x14900000,0x63,1)),
           ('plj110-ufs-root-bytes',struct.pack('<Q',total)),
           ('plj110-ufs-root-partition',struct.pack('<2Q',data['partition_first'],data['partition_blocks'])),
           ('plj110-ufs-root-guid',bytes.fromhex(data['partition_guid_hex'])),
           ('plj110-ufs-root-sha256',bytes.fromhex(data['sha256'])),
           ('plj110-ufs-root-header-sha256',bytes.fromhex(data['header_sha256'])),
           ('plj110-ufs-root-header-bytes',struct.pack('<Q',65536)),
           ('plj110-ufs-root-volume-uuid',bytes.fromhex(data['volume_uuid_hex'])),
           ('plj110-ufs-root-extents',b''.join(struct.pack('<3Q',e['file_block'],e['partition_block'],e['blocks']) for e in runs))]
    if data.get('write_policy'):
        props += [('plj110-ufs-root-write-contract',struct.pack('<2Q',1,total)),
                  ('plj110-ufs-protected-extents',b''.join(struct.pack('<2Q',e['partition_block'],e['blocks']) for e in adt_protected(data)))]
    if data.get('log_policy'):
        log=data['log_policy']
        props += [('plj110-ufs-log-bytes',struct.pack('<Q',log['bytes'])),
                  ('plj110-ufs-log-extents',b''.join(struct.pack('<3Q',e['file_block'],e['partition_block'],e['blocks']) for e in log['extents']))]
    if data.get('firmware_policy'):
        firmware=data['firmware_policy']
        props += [('plj110-ufs-bbfw-bytes',struct.pack('<Q',firmware['bytes'])),
                  ('plj110-ufs-bbfw-payload-bytes',struct.pack('<Q',firmware['payload_bytes'])),
                  ('plj110-ufs-bbfw-extents',b''.join(struct.pack('<3Q',e['file_block'],e['partition_block'],e['blocks']) for e in firmware['extents']))]
    if data.get('apfs_policy'):
        apfs=data['apfs_policy']
        props += [('plj110-ufs-apfs-bytes',struct.pack('<Q',apfs['bytes'])),
                  ('plj110-ufs-apfs-extents',b''.join(struct.pack('<3Q',e['file_block'],e['partition_block'],e['blocks']) for e in apfs['extents']))]
    apfs=data.get('apfs_policy') or {}
    if apfs.get('readonly'):
        props.append(('plj110-ufs-apfs-readonly',struct.pack('<I',1)))
    if apfs.get('role')=='cryptex-os':
        # 2026-12-12 iOS 27: the kernel mounts this volume before PID 1.
        props += [('plj110-cryptex-os-uuid',apfs['cryptex_volume_uuid'].upper().encode()+b'\0'),
                  ('plj110-cryptex-os-path',apfs['mount_point'].encode()+b'\0')]
    for name,value in props:chosen.props.append((name,0,value))
    # Publish the Data-volume fstab for the 24A446 APFS root too. The kernel window path does not
    # mount Data on this device (r2099-r2100: no volume named disk1s2 or disk1s1s2), and without
    # this node the stock mount-phase-2 logs 'data volume missing, but not required' and never
    # mounts /private/var, so the keybag, SEP-less data protection and every Data app stay down.
    if data.get('apfs_policy'):
        # 20H392 /sbin/mount -P queries getfsent() -> sysctl
        # vfs.generic.apfs.edt_fstab -> apfs.kext DT_get_fstab_entries on
        # IODeviceTree:/filesystems/fstab. DT_get_fstab_entries requires
        # os_env_type (u32 0), max_fs_entries (u32 1), and a child entry with
        # vol.fs_file, vol.fs_type, vol.fs_mntopts, vol.fs_passno (u32 2 for
        # mount-phase-2), and vol.fs_role (u16 0x40 = Data volume).
        from shared import adt
        def phandles(n):
            for k,_,v in n.props:
                if k=='AAPL,phandle':yield struct.unpack('<I',v[:4])[0]
            for c in n.children:yield from phandles(c)
        nxt=max(phandles(tree),default=0)+1
        def mk(name,props,children=()):
            n=adt.Node();n.props=[('name',0,name.encode()+b'\0')]+[(k,0,v) for k,v in props]
            n.children=list(children);return n
        data_fs=mk('data',[
            ('AAPL,phandle',struct.pack('<I',nxt+2)),
            ('vol.fs_file',b'/private/var\0'),
            ('vol.fs_type',b'rw\0'),
            ('vol.fs_mntopts',b'rw\0'),
            ('vol.fs_passno',struct.pack('<I',2)),
            ('vol.fs_role',struct.pack('<H',0x40)),
        ])
        fstab=mk('fstab',[
            ('AAPL,phandle',struct.pack('<I',nxt+1)),
            ('os_env_type',struct.pack('<I',0)),
            ('max_fs_entries',struct.pack('<I',1)),
        ],[data_fs])
        tree.children.append(mk('filesystems',[
            ('AAPL,phandle',struct.pack('<I',nxt)),
            ('DoNotUseSEP',struct.pack('<I',1)),
        ],[fstab]))
    return tree

