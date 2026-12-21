/* SPDX-License-Identifier: BSD-2-Clause */
/* ABM firmware integration adapted from QcomBaseband dd0199cf platform/coachz/
 * patches/coachz-prelink-baseband.patch and UniXNU ae687009 zzy-native-gpu-addon-mount.
 * PLJ110: original D22AP/20H392 Mav17 assets, native writable HFS, 16 KiB pages.
 * No Apple code replacement, firmware personalization or physical MD download.
 * Keep original/existing files, publish missing files atomically and hardlink
 * the second firmware path. No mount or overlay of the Cryptex/cache parents.
 */
#include <libkern/zlib.h>
#include <pexpert/device_tree.h>
#include "../../../generated/plj110_baseband_firmware.inc"

static thread_t plj110_bbfw_mount_owner;
int plj110_baseband_boot_mount_allowed(const char *source);
/* bindfs invokes this only for its boot-time entitlement exception. A boolean
 * global alone would authorize unrelated threads; require the actual caller,
 * PID1/native root, opt-in and the one fixed verified source directory. */
int plj110_baseband_boot_mount_allowed(const char *source)
{
 return __atomic_load_n(&plj110_bbfw_mount_owner,__ATOMIC_ACQUIRE)==current_thread() &&
  proc_getpid(current_proc())==1 && plj110_ufs_root_active() &&
  plj110_ufs_root_writable() && plj110_arg("plj110_bb",0)==1 &&
  !strcmp(source,"/private/var/plj110/baseband/Mav17");
}

static int plj110_bbfw_directory(proc_t p,user_addr_t scratch,user_addr_t end,const char *path)
{
 char parent[256];size_t n=strlen(path);
 if(n>=sizeof(parent)||path[0]!='/')return EINVAL;
 memcpy(parent,path,n+1);
 for(size_t i=1;i<=n;i++)if(parent[i]=='/'||!parent[i]){
  char saved=parent[i];parent[i]=0;
  int error=plj110_update_directory(p,scratch,end,parent);
  parent[i]=saved;if(error)return error;
 }
 return 0;
}

static int plj110_bbfw_equal_mode_uid(const char *path,const uint8_t digest[32],uint32_t size,mode_t mode,uid_t uid,gid_t gid)
{
 vnode_t vp=NULLVP;vfs_context_t ctx=vfs_context_kernel();
 int error=vnode_lookup(path,VNODE_LOOKUP_NOFOLLOW,&vp,ctx);if(error)return error;
 if(!vnode_isreg(vp)){vnode_put(vp);return EEXIST;}
 struct vnode_attr attributes;VATTR_INIT(&attributes);
 VATTR_WANTED(&attributes,va_data_size);VATTR_WANTED(&attributes,va_mode);
 VATTR_WANTED(&attributes,va_uid);VATTR_WANTED(&attributes,va_gid);
 error=vnode_getattr(vp,&attributes,ctx);
 if(!error&&(attributes.va_data_size!=size||(attributes.va_mode&07777)!=mode||attributes.va_uid!=uid||attributes.va_gid!=gid))error=EEXIST;
 /* Heap, not stack: PID1 -> vn_rdwr -> APFS -> container block I/O overflowed 16 KiB (465). */
 SHA256_CTX hash;uint8_t sum[32];const size_t chunk=4096;uint8_t *buffer=error?NULL:kalloc_data(chunk,Z_WAITOK);
 if(!error&&!buffer)error=ENOMEM;SHA256_Init(&hash);
 for(uint32_t off=0;!error&&off<size;){
  int n=(int)((size-off)<chunk?size-off:chunk),resid=0;
  error=vn_rdwr(UIO_READ,vp,(caddr_t)buffer,n,off,UIO_SYSSPACE,0,vfs_context_ucred(ctx),&resid,current_proc());
  if(!error&&resid)error=EIO;
  if(!error)SHA256_Update(&hash,buffer,n);off+=(uint32_t)n;
 }
 SHA256_Final(sum,&hash);if(buffer)kfree_data(buffer,chunk);if(!error&&memcmp(sum,digest,32))error=EEXIST;
 vnode_put(vp);return error;
}

static int plj110_bbfw_equal_mode(const char *path,const uint8_t digest[32],uint32_t size,mode_t mode)
{
 return plj110_bbfw_equal_mode_uid(path,digest,size,mode,0,0);
}
static int plj110_bbfw_equal(const char *path,const uint8_t digest[32],uint32_t size)
{
 return plj110_bbfw_equal_mode(path,digest,size,0644);
}

/* An existing different file or symlink is a conflict, not permission to
 * truncate it. All sources have already passed their built-in SHA256.
 * A matching leftover temp can be published after an interrupted prior boot. */
static int plj110_bbfw_write_mode_uid(proc_t p,user_addr_t scratch,user_addr_t end,
 const char *path,const uint8_t *data,uint32_t bytes,const uint8_t digest[32],mode_t mode,uid_t uid,gid_t gid,int *created)
{
 *created=0;int error=plj110_bbfw_equal_mode_uid(path,digest,bytes,mode,uid,gid);
 if(!error)return 0;if(error!=ENOENT)return error;
 char temporary[288];int n=snprintf(temporary,sizeof(temporary),"%s.plj110-bbfw-temp",path);
 if(n<0||(size_t)n>=sizeof(temporary))return E2BIG;
 size_t tn=(size_t)n+1,pn=strlen(path)+1;
 if(scratch>end||tn+pn+4096>end-scratch)return E2BIG;
 user_addr_t target=scratch+tn,buffer=target+pn;
 if((error=copyout(temporary,scratch,tn))||(error=copyout(path,target,pn)))return error;
 int32_t rv=0;int fd=-1;
 struct open_args request={.path=scratch,.flags=O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,.mode=mode};
 error=open(p,&request,&rv);
 if(error==EEXIST){error=plj110_bbfw_equal_mode_uid(temporary,digest,bytes,mode,uid,gid);if(error)return error;}
 else if(error)return error;
 else{
  fd=rv;
  struct fchmod_args chmod_request={.fd=fd,.mode=mode};error=fchmod(p,&chmod_request,&rv);
  struct fchown_args owner={.fd=fd,.uid=uid,.gid=gid};if(!error)error=fchown(p,&owner,&rv);
  for(uint32_t off=0;!error&&off<bytes;){
   uint32_t count=bytes-off<4096?bytes-off:4096;
   error=copyout(data+off,buffer,count);user_ssize_t wrote=0;
   if(!error){struct write_args write_request={.fd=fd,.cbuf=buffer,.nbyte=count};error=write(p,&write_request,&wrote);}
   if(!error&&wrote!=(user_ssize_t)count)error=EIO;off+=count;
  }
  if(!error){struct fsync_args sync={.fd=fd};error=fsync(p,&sync,&rv);}
  struct close_args close_request={.fd=fd};int ce=sys_close(p,&close_request,&rv);if(!error)error=ce;
  if(error){struct unlink_args cleanup={.path=scratch};(void)unlink(p,&cleanup,&rv);return error;}
 }
 struct link_args publish={.path=scratch,.link=target};error=link(p,&publish,&rv);
 if(error==EEXIST)error=plj110_bbfw_equal_mode_uid(path,digest,bytes,mode,uid,gid);
 if(error)return error;
 struct unlink_args cleanup={.path=scratch};error=unlink(p,&cleanup,&rv);
 if(!error)*created=1;
 return error;
}

static int plj110_bbfw_write_mode(proc_t p,user_addr_t scratch,user_addr_t end,
 const char *path,const uint8_t *data,uint32_t bytes,const uint8_t digest[32],mode_t mode,int *created)
{
 return plj110_bbfw_write_mode_uid(p,scratch,end,path,data,bytes,digest,mode,0,0,created);
}
static int plj110_bbfw_write(proc_t p,user_addr_t scratch,user_addr_t end,
 const char *path,const uint8_t *data,uint32_t bytes,const uint8_t digest[32],int *created)
{
 return plj110_bbfw_write_mode(p,scratch,end,path,data,bytes,digest,0644,created);
}

/* Own-code bridge libraries under /private/var/plj110 are rebuilt every
 * compile; a stale copy from a previous boot differs by hash, so
 * plj110_bbfw_write returns EEXIST and the caller never marks the bridge
 * installed -- the exec-env hook then silently appends nothing and
 * dyld never sees DYLD_INSERT_LIBRARIES (2026-12-17: bluetoothd chip
 * stayed BCM_4399, Safari hook absent, csflags 0x22000001 unchanged
 * because no RESTRICT/LV bits were ever set). For our own paths only,
 * unlink the stale file and retry once; the retry still hash-verifies
 * the published bytes. */
static int plj110_bbfw_write_own_mode_uid(proc_t p,user_addr_t scratch,user_addr_t end,
 const char *path,const uint8_t *data,uint32_t bytes,const uint8_t digest[32],mode_t mode,uid_t uid,gid_t gid,int *created)
{
 int error=plj110_bbfw_write_mode_uid(p,scratch,end,path,data,bytes,digest,mode,uid,gid,created);
 if(error!=EEXIST)return error;
 size_t pn=strlen(path)+1;
 if(scratch>end||pn>end-scratch)return E2BIG;
 error=copyout(path,scratch,pn);if(error)return error;
 int32_t rv=0;struct unlink_args stale={.path=scratch};
 error=unlink(p,&stale,&rv);if(error)return error;
 printf("PLJ110 BBFW: replaced stale own file %s\n",path);
 return plj110_bbfw_write_mode_uid(p,scratch,end,path,data,bytes,digest,mode,uid,gid,created);
}
static int plj110_bbfw_write_own_mode(proc_t p,user_addr_t scratch,user_addr_t end,
 const char *path,const uint8_t *data,uint32_t bytes,const uint8_t digest[32],mode_t mode,int *created)
{
 return plj110_bbfw_write_own_mode_uid(p,scratch,end,path,data,bytes,digest,mode,0,0,created);
}
static int plj110_bbfw_write_own(proc_t p,user_addr_t scratch,user_addr_t end,
 const char *path,const uint8_t *data,uint32_t bytes,const uint8_t digest[32],int *created)
{
 return plj110_bbfw_write_own_mode(p,scratch,end,path,data,bytes,digest,0644,created);
}

/* Reference logd subsystem options; existing owner settings are not changed.
 * Private logs may include modem/SIM identities and remain local. */
static int plj110_bbfw_logging(proc_t p,user_addr_t scratch,user_addr_t end)
{
 if(plj110_arg("plj110_bb_logging",1)!=1)return 0;
 static const char directory[]="/private/var/preferences/Logging/Subsystems";
 static const char *const names[]={"com.apple.telephony.abm","com.apple.telephony.bb","com.apple.CommCenter"};
 static const uint8_t options[]="<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>DEFAULT-OPTIONS</key><dict>"
  "<key>Enable-Private-Data</key><true/><key>Privacy-Enable-Level</key><string>Private</string></dict></dict></plist>\n";
 int error=plj110_bbfw_directory(p,scratch,end,directory);if(error)return error;
 uint8_t digest[32];SHA256_CTX hash;SHA256_Init(&hash);SHA256_Update(&hash,options,sizeof(options)-1);SHA256_Final(digest,&hash);
 unsigned made=0,kept=0;
 for(unsigned i=0;i<sizeof(names)/sizeof(names[0]);i++){
  char path[192];snprintf(path,sizeof(path),"%s/%s.plist",directory,names[i]);
  vnode_t vp=NULLVP;error=vnode_lookup(path,VNODE_LOOKUP_NOFOLLOW,&vp,vfs_context_kernel());
  if(!error){bool regular=vnode_isreg(vp);vnode_put(vp);if(!regular)return EEXIST;kept++;continue;}
  if(error!=ENOENT)return error;
  int created=0;error=plj110_bbfw_write(p,scratch,end,path,options,sizeof(options)-1,digest,&created);
  if(error)return error;made+=(unsigned)created;
 }
 printf("PLJ110 BBFW: private subsystem logging created %u kept %u (local only)\n",made,kept);
 return 0;
}

#if PLJ110_BBFW_PRESENT
/* External bytes come only from a separately reserved pinned file, not the
 * plugin mailbox. The built-in manifest still controls names, sizes and hashes. */
#if PLJ110_BBFW_EXTERNAL
extern int plj110_bbfw_read(uint64_t,void *,size_t);
#endif
static int plj110_bbfw_alias(proc_t p,user_addr_t scratch,user_addr_t end,
 const char *source,const char *path,const struct plj110_bbfw_file *file,int *created)
{
 *created=0;int error=plj110_bbfw_equal(path,file->sha256,file->bytes);
 if(!error)return 0;if(error!=ENOENT)return error;
 error=plj110_bbfw_equal(source,file->sha256,file->bytes);if(error)return error;
 size_t sn=strlen(source)+1,pn=strlen(path)+1;
 if(scratch>end||sn+pn>end-scratch)return E2BIG;
 if((error=copyout(source,scratch,sn))||(error=copyout(path,scratch+sn,pn)))return error;
 int32_t rv=0;struct link_args request={.path=scratch,.link=scratch+sn};error=link(p,&request,&rv);
 if(!error)*created=1;
 else if(error!=EEXIST)return error;
 /* No duplicate-copy fallback on EXDEV or other errors: qdsp is ~57 MiB. */
 return plj110_bbfw_equal(path,file->sha256,file->bytes);
}

static int plj110_bbfw_load(const uint8_t **pack)
{
 *pack=NULL;const uint8_t *bytes=NULL;
#if PLJ110_BBFW_EXTERNAL
 uint8_t *data=kalloc_data(PLJ110_BBFW_PACK_BYTES,Z_WAITOK);if(!data)return ENOMEM;
 for(uint32_t off=0;off<PLJ110_BBFW_PACK_BYTES;){
  size_t n=PLJ110_BBFW_PACK_BYTES-off;if(n>256u*1024u)n=256u*1024u;
  int error=plj110_bbfw_read(off,data+off,n);
  if(error){kfree_data(data,PLJ110_BBFW_PACK_BYTES);return error;}off+=(uint32_t)n;
 }
 bytes=data;
#else
 if((uint64_t)(plj110_bbfw_pack_end-plj110_bbfw_pack)!=PLJ110_BBFW_PACK_BYTES)return EINVAL;
 bytes=plj110_bbfw_pack;
#endif
 SHA256_CTX hash;uint8_t digest[32];SHA256_Init(&hash);SHA256_Update(&hash,bytes,PLJ110_BBFW_PACK_BYTES);SHA256_Final(digest,&hash);
 if(memcmp(bytes,"PLJ110BBF001",8)||memcmp(digest,plj110_bbfw_pack_sha256,32)){
#if PLJ110_BBFW_EXTERNAL
  kfree_data(data,PLJ110_BBFW_PACK_BYTES);
#endif
  return EINVAL;
 }
 *pack=bytes;return 0;
}

static voidpf plj110_bbfw_zalloc(voidpf opaque __unused,uInt items,uInt size)
{
 if(size&&items>(SIZE_MAX-16)/size)return Z_NULL;
 size_t bytes=(size_t)items*size+16;uint8_t *block=kalloc_data(bytes,Z_WAITOK|Z_ZERO);
 if(!block)return Z_NULL;memcpy(block,&bytes,sizeof(bytes));return block+16;
}
static void plj110_bbfw_zfree(voidpf opaque __unused,voidpf address)
{
 if(!address)return;uint8_t *block=(uint8_t *)address-16;size_t bytes=0;
 memcpy(&bytes,block,sizeof(bytes));kfree_data(block,bytes);
}
static int plj110_bbfw_decode(const uint8_t *pack,const struct plj110_bbfw_file *file,uint8_t **out)
{
 *out=NULL;
 if(file->offset<16||file->offset>PLJ110_BBFW_PACK_BYTES||!file->packed||
  file->packed>PLJ110_BBFW_PACK_BYTES-file->offset||file->bytes>64u*1024u*1024u)return EINVAL;
 size_t allocated=file->bytes?file->bytes:1;
 uint8_t *data=kalloc_data(allocated,Z_WAITOK);if(!data)return ENOMEM;
 z_stream stream={0};stream.zalloc=plj110_bbfw_zalloc;stream.zfree=plj110_bbfw_zfree;
 stream.next_in=(Bytef *)(uintptr_t)(pack+file->offset);stream.avail_in=file->packed;
 stream.next_out=data;stream.avail_out=(uInt)allocated;
 int error=inflateInit(&stream)==Z_OK?0:ENOMEM;
 if(!error){int result=inflate(&stream,Z_FINISH);
  error=result==Z_STREAM_END&&stream.total_out==file->bytes&&!stream.avail_in?0:EINVAL;
  inflateEnd(&stream);
 }
 if(!error){SHA256_CTX hash;uint8_t digest[32];SHA256_Init(&hash);SHA256_Update(&hash,data,file->bytes);SHA256_Final(digest,&hash);
  if(memcmp(digest,file->sha256,32))error=EINVAL;}
 if(error){kfree_data(data,allocated);}else{*out=data;}
 return error;
}

static int plj110_bbfw_mount(proc_t p,user_addr_t scratch,user_addr_t end,const char *point)
{
 static const char source[]="/private/var/plj110/baseband/Mav17";
 size_t pn=strlen(point)+1;
 if(scratch>end||7+pn+sizeof(source)>end-scratch)return E2BIG;
 int error=plj110_bbfw_directory(p,scratch,end,point);if(error)return error;
 struct mount_args request={.type=scratch,.path=scratch+7,.flags=MNT_RDONLY,.data=scratch+7+pn};int32_t rv=0;
 if((error=copyout("bindfs",request.type,7))||(error=copyout(point,request.path,pn))||
  (error=copyout(source,request.data,sizeof(source))))return error;
 __atomic_store_n(&plj110_bbfw_mount_owner,current_thread(),__ATOMIC_RELEASE);
 error=mount(p,&request,&rv);
 __atomic_store_n(&plj110_bbfw_mount_owner,NULL,__ATOMIC_RELEASE);
 if(error)return error;
 /* Verify the authoritative visible view, not merely mount() returning 0. */
 for(unsigned i=0;i<sizeof(plj110_bbfw_files)/sizeof(plj110_bbfw_files[0]);i++){
  char path[288];int n=snprintf(path,sizeof(path),"%s/%s",point,plj110_bbfw_files[i].name);
  if(n<0||(size_t)n>=sizeof(path))return E2BIG;
  error=plj110_bbfw_equal(path,plj110_bbfw_files[i].sha256,plj110_bbfw_files[i].bytes);if(error)return error;
 }
 return 0;
}
#endif

static int plj110_prepare_baseband_firmware(proc_t p,user_addr_t scratch,user_addr_t end)
{
 if(plj110_arg("plj110_bb",0)!=1||!plj110_ufs_root_active())return 0;
 if(!plj110_ufs_root_writable()||!proc_is64bit(p)||proc_getpid(p)!=1)return EROFS;
 /* rev252hk: BBUpdater (as _wireless) extends bbfs/efs1.bin with ftruncate; the root mount's 1% HFS
  * reserve (164 MiB of 16 GiB) left non-root ~3 MiB of the 167 MiB free -> ENOSPC -> "Failed to create
  * scratch ... (11)". Lower it (only lowers); plj110_hfs_reserve_mb=<MiB>, default 16. */
 {
  extern int plj110_hfs_lower_reserve(mount_t,uint64_t,uint64_t *,uint64_t *,uint64_t *);
  int mb=plj110_arg("plj110_hfs_reserve_mb",16);
  uint64_t before=0,after=0,free_bytes=0;int rerr=EINVAL;
  vnode_t root=vfs_rootvnode();
  if(root!=NULLVP){
   if(mb>=0)rerr=plj110_hfs_lower_reserve(vnode_mount(root),(uint64_t)mb<<20,&before,&after,&free_bytes);
   vnode_put(root);
  }
  printf("PLJ110 BBFW: root HFS reserve %llu -> %llu KiB, free %llu KiB, non-root usable %llu KiB errno=%d\n",
   before>>10,after>>10,free_bytes>>10,free_bytes>after?(free_bytes-after)>>10:0,rerr);
 }
 int logging=plj110_bbfw_logging(p,scratch,end);
 if(logging)printf("PLJ110 BBFW: logging setup errno=%d; existing settings preserved\n",logging);
 if(plj110_arg("plj110_bb_firmware",1)!=1)return 0;
#if !PLJ110_BBFW_PRESENT
 /* rev252ff: BootControllerLegacy::prepare is only stat(firmwarePath) (ABM 20H392 0x1b7f332d0).
  * Create the two empty firmware directories so that existence check can pass; no files, no mount. */
 {
  int standalone=plj110_bbfw_directory(p,scratch,end,"/usr/standalone/firmware/Baseband/Mav17");
  int preboot=ENOENT;DTEntry chosen=NULL;const void *value=NULL;unsigned value_size=0;
  if(SecureDTLookupEntry(NULL,"/chosen",&chosen)==kSuccess&&
   SecureDTGetProperty(chosen,"boot-manifest-hash",&value,&value_size)==kSuccess&&value_size&&value_size<=48){
   char name[97]={0},point[256];
   for(unsigned i=0;i<value_size;i++)snprintf(name+2*i,3,"%02X",((const uint8_t *)value)[i]);
   snprintf(point,sizeof(point),"/private/preboot/%s/usr/local/standalone/firmware/Baseband/Mav17",name);
   preboot=plj110_bbfw_directory(p,scratch,end,point);
  }
  printf("PLJ110 BBFW: Mav17 input absent; empty directories only (existence check) standalone errno=%d personalized errno=%d\n",standalone,preboot);
 }
 return 0;
#else
 const uint8_t *pack=NULL;int error=plj110_bbfw_load(&pack);
 if(error){printf("PLJ110 BBFW: pack load/verify external=%u errno=%d; firmware not installed\n",PLJ110_BBFW_EXTERNAL,error);return error;}
 unsigned count=sizeof(plj110_bbfw_files)/sizeof(plj110_bbfw_files[0]),written=0,same=0,linked=0;int result=0;
 /* Validate every member before any file is installed. */
 for(unsigned i=0;i<count;i++){uint8_t *data=NULL;error=plj110_bbfw_decode(pack,&plj110_bbfw_files[i],&data);
  if(error){result=error;goto release_pack;}kfree_data(data,plj110_bbfw_files[i].bytes?plj110_bbfw_files[i].bytes:1);}
 /* rev252gg: write the files straight into the two paths ABM looks at (no bindfs): ABM 20H392
  * BootControllerLegacy::prepare stats capabilities::bb::radio::getPersonalizedFirmwarePath(),
  * BBUpdater then reads info.plist, Options.plist and MBN files from it. */
 char points[2][256];unsigned npoints=0;
 snprintf(points[npoints++],sizeof(points[0]),"/usr/standalone/firmware/Baseband/Mav17");
 {DTEntry chosen=NULL;const void *value=NULL;unsigned value_size=0;
  if(SecureDTLookupEntry(NULL,"/chosen",&chosen)==kSuccess&&
   SecureDTGetProperty(chosen,"boot-manifest-hash",&value,&value_size)==kSuccess&&value_size&&value_size<=48){
   char name[97]={0};
   for(unsigned i=0;i<value_size;i++)snprintf(name+2*i,3,"%02X",((const uint8_t *)value)[i]);
   snprintf(points[npoints++],sizeof(points[0]),"/private/preboot/%s/usr/local/standalone/firmware/Baseband/Mav17",name);
  }}
 int directories[2]={0};
 for(unsigned k=0;k<npoints;k++){
  directories[k]=plj110_bbfw_directory(p,scratch,end,points[k]);
  if(directories[k]){printf("PLJ110 BBFW: directory %s errno=%d\n",points[k],directories[k]);if(!result)result=directories[k];}
 }
 /* Prefer either existing verified copy. Never replace it just to deduplicate
  * old installs. Missing files get exactly one data copy, then hardlink aliases. */
 for(unsigned i=0;i<count;i++){
  const struct plj110_bbfw_file *file=&plj110_bbfw_files[i];char paths[2][320];int state[2],source=-1,missing=-1;
  bool conflict=false;
  for(unsigned k=0;k<npoints;k++){
   int n=snprintf(paths[k],sizeof(paths[k]),"%s/%s",points[k],file->name);
   state[k]=directories[k]?directories[k]:(n<0||(size_t)n>=sizeof(paths[k]))?E2BIG:plj110_bbfw_equal(paths[k],file->sha256,file->bytes);
   if(!state[k]){source=(int)k;same++;}
   else if(state[k]==ENOENT){if(missing<0)missing=(int)k;}
   else{printf("PLJ110 BBFW: %s errno=%d (kept)\n",paths[k],state[k]);if(!result)result=state[k];conflict=true;}
  }
  if(conflict||missing<0)continue;
  if(source<0){
   uint8_t *data=NULL;error=plj110_bbfw_decode(pack,file,&data);if(error){if(!result)result=error;continue;}
   int made=0;error=plj110_bbfw_write(p,scratch,end,paths[missing],data,file->bytes,file->sha256,&made);
   kfree_data(data,file->bytes?file->bytes:1);
   if(!error)error=plj110_bbfw_equal(paths[missing],file->sha256,file->bytes);
   if(error){printf("PLJ110 BBFW: write %s errno=%d\n",paths[missing],error);if(!result)result=error;continue;}
   written+=(unsigned)made;source=missing;state[source]=0;
  }
  for(unsigned k=0;k<npoints;k++)if(state[k]==ENOENT){
   int made=0;error=plj110_bbfw_alias(p,scratch,end,paths[source],paths[k],file,&made);
   if(error){printf("PLJ110 BBFW: link %s errno=%d\n",paths[k],error);if(!result)result=error;continue;}
   linked+=(unsigned)made;
  }
 }
 printf("PLJ110 BBFW: original 20H392 Mav17 files %u in %u paths written %u linked %u same %u external %u complete %u result errno=%d (direct write, no ticket/MD download)\n",count,npoints,written,linked,same,PLJ110_BBFW_EXTERNAL,PLJ110_BBFW_COMPLETE,result);
release_pack:
#if PLJ110_BBFW_EXTERNAL
 {uint8_t *owned=(uint8_t *)(uintptr_t)pack;kfree_data(owned,PLJ110_BBFW_PACK_BYTES);}
#endif
 return result;
#endif
}

/* PLJ110 MD DHL capture: write the RAM ring (two segments, oldest first) to a new
 * file once. Called from the modem capture thread (plj110_modem.inc). */
int plj110_mdlog_save(const char *path,const void *a,uint64_t an,const void *b,uint64_t bn);
int plj110_mdlog_save(const char *path,const void *a,uint64_t an,const void *b,uint64_t bn)
{
 vnode_t vp=NULLVP;vfs_context_t ctx=vfs_context_kernel();
 int error=vnode_open(path,O_CREAT|O_TRUNC|FWRITE|O_NOFOLLOW,0644,0,&vp,ctx);if(error)return error;
 off_t off=0;const void *seg[2]={a,b};uint64_t len[2]={an,bn};
 for(unsigned s=0;s<2&&!error;s++)for(uint64_t d=0;d<len[s]&&!error;){
  int n=(int)((len[s]-d)>(1u<<20)?(1u<<20):(len[s]-d)),resid=0;
  error=vn_rdwr(UIO_WRITE,vp,(caddr_t)((const uint8_t *)seg[s]+d),n,off,UIO_SYSSPACE,0,vfs_context_ucred(ctx),&resid,current_proc());
  if(!error&&resid)error=EIO;d+=(uint64_t)n;off+=n;
 }
 int e2=VNOP_FSYNC(vp,MNT_WAIT,ctx);if(!error)error=e2;
 vnode_close(vp,FWRITE,ctx);return error;
}

/* ---- iOS 27 (24A446, D93AP) Mav24 view -------------------------------------------------------
 * 24A446 BBUpdater has no Mav17 (EUR13) path; with the telephony model D93AP it boots the EUR20
 * Mav24 flow and reads /usr/standalone/firmware/Baseband/Mav24. The PLJ110 bridge drops image data,
 * so the boot image carries a sparse copy: every file at its real size with the real ELF header,
 * program headers, hash/non-load and small segments (plj110/tools/baseband_firmware_mav24.py); large
 * load segments are holes. bbcfg.mbn (64 MB carrier bundle) keeps its first MiB unless the pinned
 * firmware file (firmware_policy, like the plugin mailbox) carries an PLJ110BBF024 part with the original
 * bytes; then the original replaces the sparse copy. Apple files are never replaced. */
#if __has_include("../../../generated/plj110_baseband_mav24.inc")
#include "../../../generated/plj110_baseband_mav24.inc"
#endif
#if defined(PLJ110_BBFW24_PRESENT)
int plj110_telephony_model(char *out,size_t size);
int plj110_telephony_model(char *out,size_t size)
{
 static int logged;
 if(!out||size<6||!plj110_early_is()||!plj110_apfs_root()||plj110_arg("plj110_bb",0)!=1||
  plj110_arg("plj110_bb_d93",1)!=1)return 0;
 char name[MAXCOMLEN+1]={0};proc_selfname(name,sizeof(name));
 if(strcmp(name,"CommCenter")&&strcmp(name,"abm-helper"))return 0;
 bzero(out,size);strlcpy(out,"D93AP",size);
 if(logged<4){logged++;printf("PLJ110 BB D93: hw.model D93AP for %s (telephony radio Mav24)\n",name);}
 return 1;
}

/* The pinned firmware file keeps the Mav17 pack at 0 (34 MiB slot, unchanged for the D22 path) and
 * appends the original Mav24 bbcfg: at 34 MiB "PLJ110BBF024", u64 size, sha256; data 4096 bytes later. */
#define PLJ110_BBFW24_PACK_BASE (34ull<<20)
#define PLJ110_BBFW24_PACK_HEADER (PLJ110_BBFW24_PACK_BASE+4096u)
extern int plj110_bbfw_read(uint64_t,void *,size_t);
static int plj110_bbfw24_external(const struct plj110_bbfw24_file *f)
{
 if(strcmp(f->name,"bbcfg.mbn")||plj110_arg("plj110_bb_bbcfg",1)!=1)return ENOENT;
 uint8_t h[48];int e=plj110_bbfw_read(PLJ110_BBFW24_PACK_BASE,h,sizeof(h));if(e)return e;
 uint64_t n;memcpy(&n,h+8,8);
 if(memcmp(h,"PLJ110BBF024",8)||n!=f->bytes||memcmp(h+16,f->real_sha256,32))return ENOENT;
 return 0;
}

/* 0: the file is exactly the wanted content. ESTALE: it is our sparse copy and the original is wanted.
 * EEXIST: something else (kept). */
static int plj110_bbfw24_equal(const char *path,const struct plj110_bbfw24_file *f,bool original)
{
 vnode_t vp=NULLVP;vfs_context_t ctx=vfs_context_kernel();
 int e=vnode_lookup(path,VNODE_LOOKUP_NOFOLLOW,&vp,ctx);if(e)return e;
 if(!vnode_isreg(vp)){vnode_put(vp);return EEXIST;}
 struct vnode_attr a;VATTR_INIT(&a);VATTR_WANTED(&a,va_data_size);VATTR_WANTED(&a,va_mode);
 VATTR_WANTED(&a,va_uid);VATTR_WANTED(&a,va_gid);
 e=vnode_getattr(vp,&a,ctx);
 if(!e&&(a.va_data_size!=f->bytes||(a.va_mode&07777)!=0644||a.va_uid||a.va_gid))e=EEXIST;
 const size_t chunk=65536;uint8_t *b=e?NULL:kalloc_data(chunk,Z_WAITOK);if(!e&&!b)e=ENOMEM;
 bool sparse_ok=!e;
 for(uint32_t i=0;sparse_ok&&i<f->count;i++){
  const struct plj110_bbfw24_extent *x=&f->extents[i];
  for(uint32_t off=0;sparse_ok&&off<x->bytes;){
   int n=(int)((x->bytes-off)<chunk?x->bytes-off:chunk),resid=0;
   int r=vn_rdwr(UIO_READ,vp,(caddr_t)b,n,(off_t)x->offset+off,UIO_SYSSPACE,0,vfs_context_ucred(ctx),&resid,current_proc());
   if(r||resid||memcmp(b,x->data+off,(size_t)n))sparse_ok=false;off+=(uint32_t)n;
  }
 }
 if(!e&&original){
  /* The original matches only by its full digest. */
  SHA256_CTX h;uint8_t d[32];SHA256_Init(&h);
  for(uint64_t off=0;!e&&off<f->bytes;){
   int n=(int)((f->bytes-off)<chunk?f->bytes-off:chunk),resid=0;
   e=vn_rdwr(UIO_READ,vp,(caddr_t)b,n,(off_t)off,UIO_SYSSPACE,0,vfs_context_ucred(ctx),&resid,current_proc());
   if(!e&&resid)e=EIO;if(!e)SHA256_Update(&h,b,(size_t)n);off+=(uint64_t)n;
  }
  SHA256_Final(d,&h);
  if(!e)e=!memcmp(d,f->real_sha256,32)?0:sparse_ok?ESTALE:EEXIST;
 } else if(!e)e=sparse_ok?0:EEXIST;
 if(b)kfree_data(b,chunk);vnode_put(vp);return e;
}

static int plj110_bbfw24_write(proc_t p,user_addr_t scratch,user_addr_t end,const char *path,
 const struct plj110_bbfw24_file *f,bool original)
{
 char temporary[288];int n=snprintf(temporary,sizeof(temporary),"%s.plj110-bbfw24-temp",path);
 if(n<0||(size_t)n>=sizeof(temporary))return E2BIG;
 size_t tn=(size_t)n+1,pn=strlen(path)+1;
 if(scratch>end||tn+pn+4096>end-scratch)return E2BIG;
 user_addr_t target=scratch+tn,buffer=target+pn;
 int error;if((error=copyout(temporary,scratch,tn))||(error=copyout(path,target,pn)))return error;
 int32_t rv=0;struct unlink_args stale={.path=scratch};(void)unlink(p,&stale,&rv);
 struct open_args request={.path=scratch,.flags=O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,.mode=0644};
 error=open(p,&request,&rv);if(error)return error;
 int fd=rv;
 struct fchmod_args mode={.fd=fd,.mode=0644};error=fchmod(p,&mode,&rv);
 struct fchown_args owner={.fd=fd,.uid=0,.gid=0};if(!error)error=fchown(p,&owner,&rv);
 const size_t chunk=256u*1024u;uint8_t *ext=NULL;
 if(!error&&original){ext=kalloc_data(chunk,Z_WAITOK);if(!ext)error=ENOMEM;}
 if(original){
  for(uint64_t off=0;!error&&off<f->bytes;){
   size_t want=(size_t)((f->bytes-off)<chunk?f->bytes-off:chunk);
   error=plj110_bbfw_read(PLJ110_BBFW24_PACK_HEADER+off,ext,want);
   for(size_t k=0;!error&&k<want;){
    size_t c=want-k<4096?want-k:4096;error=copyout(ext+k,buffer,c);user_ssize_t wrote=0;
    if(!error){struct pwrite_args w={.fd=fd,.buf=buffer,.nbyte=c,.offset=(off_t)(off+k)};error=pwrite(p,&w,&wrote);}
    if(!error&&wrote!=(user_ssize_t)c)error=EIO;k+=c;
   }
   off+=want;
  }
 } else {
  for(uint32_t i=0;!error&&i<f->count;i++){
   const struct plj110_bbfw24_extent *x=&f->extents[i];
   for(uint32_t k=0;!error&&k<x->bytes;){
    uint32_t c=x->bytes-k<4096?x->bytes-k:4096;error=copyout(x->data+k,buffer,c);user_ssize_t wrote=0;
    if(!error){struct pwrite_args w={.fd=fd,.buf=buffer,.nbyte=c,.offset=(off_t)x->offset+k};error=pwrite(p,&w,&wrote);}
    if(!error&&wrote!=(user_ssize_t)c)error=EIO;k+=c;
   }
  }
 }
 if(ext)kfree_data(ext,chunk);
 if(!error){struct ftruncate_args t={.fd=fd,.length=(off_t)f->bytes};error=ftruncate(p,&t,&rv);}
 if(!error){struct fsync_args sync={.fd=fd};error=fsync(p,&sync,&rv);}
 struct close_args close_request={.fd=fd};int ce=sys_close(p,&close_request,&rv);if(!error)error=ce;
 if(!error)error=plj110_bbfw24_equal(temporary,f,original);
 if(!error){struct rename_args mv={.from=scratch,.to=target};error=rename(p,&mv,&rv);}
 if(error){struct unlink_args cleanup={.path=scratch};(void)unlink(p,&cleanup,&rv);}
 return error;
}

static int plj110_bbfw24_install(proc_t p,user_addr_t scratch,user_addr_t end)
{
 if(proc_getpid(p)!=1||!plj110_apfs_root()||plj110_arg("plj110_bb",0)!=1||plj110_arg("plj110_bb_d93",1)!=1)return 0;
 static const char *const dirs[]={"/usr/standalone/firmware/Baseband/" PLJ110_BBFW24_DIR,
  "/usr/local/standalone/firmware/Baseband/" PLJ110_BBFW24_DIR};
 int result=0;unsigned written=0,same=0,kept=0,originals=0;
 for(unsigned d=0;d<sizeof(dirs)/sizeof(dirs[0]);d++){
  int e=plj110_bbfw_directory(p,scratch,end,dirs[d]);
  if(e){printf("PLJ110 BBFW24: directory %s errno=%d\n",dirs[d],e);if(!result)result=e;continue;}
  for(unsigned i=0;i<sizeof(plj110_bbfw24_files)/sizeof(plj110_bbfw24_files[0]);i++){
   const struct plj110_bbfw24_file *f=&plj110_bbfw24_files[i];char path[288];
   int n=snprintf(path,sizeof(path),"%s/%s",dirs[d],f->name);if(n<0||(size_t)n>=sizeof(path)){result=E2BIG;continue;}
   bool original=!plj110_bbfw24_external(f);if(original&&!d)originals++;
   e=plj110_bbfw24_equal(path,f,original);
   if(!e){same++;continue;}
   if(e!=ENOENT&&e!=ESTALE){kept++;printf("PLJ110 BBFW24: %s errno=%d (kept)\n",path,e);if(!result)result=e;continue;}
   e=plj110_bbfw24_write(p,scratch,end,path,f,original);
   if(e){printf("PLJ110 BBFW24: write %s errno=%d\n",path,e);if(!result)result=e;continue;}
   written++;
  }
 }
 printf("PLJ110 BBFW24: Mav24 24A446 files %u x %u dirs written %u same %u kept %u original-bbcfg %u stored %u bytes errno=%d\n",
  (unsigned)(sizeof(plj110_bbfw24_files)/sizeof(plj110_bbfw24_files[0])),(unsigned)(sizeof(dirs)/sizeof(dirs[0])),written,same,kept,originals,
  PLJ110_BBFW24_STORED_BYTES,result);
 return result;
}
#endif
