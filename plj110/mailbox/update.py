#!/usr/bin/env python3
"""Stage a built PLJ110 plugin package into the fixed pinned mailbox from Android.
Never writes HFS metadata or boot; commit header is published last.
"""
from pathlib import Path
import argparse,hashlib,json,os,shlex,struct,subprocess,sys
P=Path(__file__).resolve().parent;ROOT=P.parents[1];SERIAL=os.environ.get('PLJ110_SERIAL','');TOOL='/data/local/tmp/plj110-ios-pan92-20261027-1215/pinfile';DEV=None;B=4096
sys.path.insert(0,str(ROOT/'plj110/tools'))
from userdata_device import resolve_userdata

# r2192 compares the first eight bytes, then the 32-byte identity at +8.
# Assigning a longer literal to packet[:8] grows a bytearray before staging.
COMMIT_TAG = b'PLJ110UP'

def build_packet(pkg, desc, capacity):
 files=desc['files'];size=desc['payload_end']
 if not files or size<=B or size>capacity or size%B:raise ValueError('payload size')
 digest=hashlib.sha256(json.dumps(files,sort_keys=True,separators=(',',':')).encode()).digest()
 if digest.hex()!=desc['identity']:raise ValueError('package identity mismatch')
 packet=bytearray(size)
 struct.pack_into('<8s32s',packet,0,COMMIT_TAG,digest)
 end=B
 for x in files:
  data=(pkg/x['source']).read_bytes();off=x['offset']
  if len(data)!=x['bytes'] or hashlib.sha256(data).hexdigest()!=x['sha256'] or off<end or off%B or off+len(data)>size:raise ValueError('package input mismatch')
  end=off+len(data)
  packet[off:end]=data
 if len(packet)!=size:raise ValueError('mailbox packet length changed')
 return packet

def mailbox_paths(m,tool):
 # The host's board name changed, but Android's immutable files did not.
 # Resolve once from the provisioned directory, then check these exact paths
 # against inode, size, flags and FIEMAP before invalidating the commit.
 directory=Path(tool).parent
 paths={}
 for item in m['files']:
  path=Path(item['file'])
  if directory.name.endswith('-ios-pan92-20261027-1215') and path.parent.name=='plj110-metal-update-20261029':
   prefix=directory.name.split('-',1)[0]
   path=path.parent.with_name(prefix+'-metal-update-20261029')/path.name
  if item['android_extents']['file']!=item['file']:
   raise ValueError('inconsistent mailbox FIEMAP path')
  paths[item['file']]=str(path)
 return paths

def adb(c,data=None):
 p=subprocess.run(['adb','-s',SERIAL]+(['exec-out'] if data is None else ['shell','-T'])+['su','-c',c],input=data,capture_output=True,timeout=120)
 if p.returncode:raise RuntimeError((p.stdout+p.stderr)[-1500:].decode(errors='replace'))
 return p.stdout

def main():
 global SERIAL
 ap=argparse.ArgumentParser();ap.add_argument('candidate',type=Path);ap.add_argument('--serial',default=SERIAL)
 ap.add_argument('--root-manifest',type=Path,help='device root-manifest.json (default: root_manifest in plj110/build/local.json)')
 ap.add_argument('--root-check',type=Path,help='custom root verification script instead of plj110/tools/check_plaintext_root.py')
 a=ap.parse_args()
 SERIAL=a.serial
 if not SERIAL:raise SystemExit('pass --serial or set PLJ110_SERIAL')
 # The root preflight is never skipped: check_plaintext_root.py verifies the
 # device serial, pin+immutable, inode, FIEMAP, userdata geometry, dm route and
 # the live HFS/APFS UUID/geometry against the private root manifest.
 manifest=a.root_manifest
 if manifest is None:
  local=ROOT/'plj110/build/local.json'
  cfg=json.loads(local.read_text()) if local.is_file() else {}
  manifest=Path(cfg['root_manifest']).expanduser() if cfg.get('root_manifest') else None
  if manifest is not None and not manifest.is_absolute():manifest=ROOT/manifest
 if a.root_check is None and manifest is None:raise SystemExit('pass --root-manifest (or set root_manifest in plj110/build/local.json) or --root-check')
 global TOOL,DEV
 rm=None
 if manifest is not None:
  rm=json.loads(manifest.read_text())
  if rm.get('root_kind') == 'apfs-container-24A446':
   from ios27_root_manifest import provisioned_pinfile
   TOOL=provisioned_pinfile(rm)
  else:
   TOOL=str(Path(rm['device_file']).parent/'pinfile')
 pkg=a.candidate/'plugin-package'
 desc=json.loads((pkg/'mailbox.json').read_text());m=json.loads((P/'mailbox-manifest.json').read_text())
 packet=build_packet(pkg,desc,m['logical_blocks']*B)
 paths=mailbox_paths(m,TOOL)
 if a.root_check is not None:subprocess.run(['/bin/bash',str(a.root_check.resolve())],check=True)
 else:subprocess.run(['python3','-I',str(ROOT/'plj110/tools/check_plaintext_root.py'),'--manifest',str(manifest),'--serial',SERIAL],check=True)
 # UFS sdX letters change between Android boots. Select the same verified
 # physical userdata route for all raw reads/writes, never a guessed sdX path.
 DEV=resolve_userdata(lambda command:adb(command).decode(),rm)
 print('Verified physical userdata:',DEV,flush=True)
 for f in m['files']:
  device_path=paths[f['file']];path=shlex.quote(device_path)
  status=adb(f'{TOOL} status {path}; lsattr {path}; stat -c "%i %s" {path}').decode()
  if ': pinned (GC move failures 0)' not in status or 'i' not in status.splitlines()[1].split()[0] or status.splitlines()[-1]!=f"{f['inode']} {f['bytes']}":raise ValueError('mailbox identity or protection changed: '+path)
  actual=json.loads(adb(f'{TOOL} extents {path} --json'))
  if actual!={**f['android_extents'],'file':device_path}:raise ValueError('mailbox extent map changed: '+path)
 def write_at(logical,data):
  if logical%B or len(data)%B:raise ValueError('unaligned write')
  left=len(data);idx=0
  while left:
   row=next((x for x in m['map'] if x['logical_block']*B<=logical<(x['logical_block']+x['blocks'])*B),None)
   if row is None:raise ValueError('unmapped mailbox offset')
   within=logical-row['logical_block']*B;off=row['file_block']*B+within;n=min(left,row['blocks']*B-within,256*1024);path=shlex.quote(paths[row['file']]);chunk=data[idx:idx+n]
   old=adb(f'{TOOL} rawreadat {path} {DEV} {off} {n} 2>/dev/null')
   if len(old)!=n:raise RuntimeError('short mailbox read')
   if old!=chunk:
    out=adb(f'{TOOL} rawwriteat {path} {DEV} {off} {hashlib.sha256(old).hexdigest()} --yes',chunk).decode()
    if f'wrote {n} bytes' not in out or 'sha256 read back: '+hashlib.sha256(chunk).hexdigest() not in out:raise RuntimeError('write readback failed')
   logical+=n;idx+=n;left-=n
 # Never leave a valid commit marker while replacing the payload.
 write_at(0,bytes(B));print('Mailbox marker invalidated',flush=True)
 for off in range(B,len(packet),1024*1024):
  write_at(off,packet[off:min(off+1024*1024,len(packet))])
  if off%(8*1024*1024)==B:print('Staged',off,'/',len(packet),'bytes',flush=True)
 write_at(0,packet[:B]);print('Mailbox committed:',len(packet),'bytes; each written range read back',flush=True)

if __name__=='__main__':main()
