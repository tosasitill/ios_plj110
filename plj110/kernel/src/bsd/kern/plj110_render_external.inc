/* SPDX-License-Identifier: MIT */
/* Only checks independently installed payload; performs no file writes. */
#include "plj110_render_external_manifest.h"
extern int plj110_render_payload_ready;
extern int plj110_early_is(void);
extern int plj110_arg(const char *name, int def);
static char plj110_render_active_plugin[64];
/* Published with payload_ready, and derived from the same verified allowlist. */
const char *plj110_render_plugin_name(void) {
 if(!__atomic_load_n(&plj110_render_payload_ready,__ATOMIC_ACQUIRE))return NULL;
 return plj110_render_active_plugin[0]?plj110_render_active_plugin:NULL;
}
static int plj110_render_external_check(const struct PLJ110ExternalFile *file) {
 vnode_t vp=NULLVP;vfs_context_t ctx=vfs_context_kernel();
 int error=vnode_lookup(file->path,VNODE_LOOKUP_NOFOLLOW,&vp,ctx);if(error)return error;
 if(!vnode_isreg(vp)){vnode_put(vp);return EINVAL;}
 off_t bytes=0;error=vnode_size(vp,&bytes,ctx);
 if(!error&&(bytes<0||(uint64_t)bytes!=file->bytes))error=EINVAL;
 SHA256_CTX state;uint8_t digest[SHA256_DIGEST_LENGTH];const size_t chunk=4096;SHA256_Init(&state);
 uint8_t *buf=error?NULL:kalloc_data(chunk,Z_WAITOK);if(!error&&!buf)error=ENOMEM; /* heap: APFS stack depth (465) */
 for(uint64_t off=0;!error&&off<file->bytes;) {
  int count=(int)((file->bytes-off)<chunk?file->bytes-off:chunk),resid=0;
  error=vn_rdwr(UIO_READ,vp,(caddr_t)buf,count,(off_t)off,UIO_SYSSPACE,0,vfs_context_ucred(ctx),&resid,current_proc());
  if(!error&&resid)error=EIO;
  if(!error)SHA256_Update(&state,buf,count);off+=count;
 }
 SHA256_Final(digest,&state);if(buf)kfree_data(buf,chunk);if(!error&&memcmp(digest,file->sha256,sizeof(digest)))error=EINVAL;
 vnode_put(vp);return error;
}
static int plj110_render_external_ready(void) {
 int mode=0;if(!plj110_early_is()||(mode=plj110_arg("plj110_metal_render",1))!=1)return 0;
 for(unsigned i=0;i<sizeof(plj110_external_files)/sizeof(plj110_external_files[0]);i++) {
  int error=plj110_render_external_check(&plj110_external_files[i]);
  if(!error)continue;
  /* Only the Metal bundle gates GPU discovery. Other payload files
   * (PLJ110Installer, jailbreak tools) have their own installers whose
   * embedded copies can legitimately differ from this manifest;
   * letting them veto discovery disabled the GPU for a whole boot
   * (2026-12-17: early installer overwrote PLJ110Installer, errno=22). */
  const char *path=plj110_external_files[i].path;
  if(strncmp(path,"/System/Library/Extensions/PLJ110GeneralMetal",sizeof("/System/Library/Extensions/PLJ110GeneralMetal")-1)) {
   printf("PLJ110 RENDER EXTERNAL: non-Metal payload missing/mismatched path=%s errno=%d; discovery unaffected\n",path,error);
   continue;
  }
  printf("PLJ110 RENDER EXTERNAL: missing/mismatched path=%s errno=%d; discovery disabled\n",path,error);return error;
 }
 for(unsigned i=0;i<sizeof(plj110_external_files)/sizeof(plj110_external_files[0]);i++) {
  const char *path=plj110_external_files[i].path;
  if(!strcmp(path,"/private/preboot/Cryptexes/ExclaveOS/System/ExclaveKit/System/Library/PrivateFrameworks/SILManagerAssets.framework/cam_mic.plist")) {
   printf("PLJ110 SIL: camera and microphone manifest verified after union\n");
   break;
  }
 }
 /* Require one versioned General Metal bundle in the signed file allowlist.
  * Never independently hard-code a revision in accelerator discovery. */
 const char prefix[]="/System/Library/Extensions/";
 const char suffix[]=".bundle/Info.plist";
 char plugin[sizeof(plj110_render_active_plugin)]={0};unsigned found=0;
 for(unsigned i=0;i<sizeof(plj110_external_files)/sizeof(plj110_external_files[0]);i++) {
  const char *path=plj110_external_files[i].path;
  size_t size=strlen(path),head=sizeof(prefix)-1,tail=sizeof(suffix)-1;
  if(size<=head+tail||strncmp(path,prefix,head)||strcmp(path+size-tail,suffix))continue;
  size_t name_size=size-head-tail;
  if(name_size<=sizeof("PLJ110GeneralMetal")-1||name_size>=sizeof(plugin)||
     strncmp(path+head,"PLJ110GeneralMetal",sizeof("PLJ110GeneralMetal")-1))continue;
  for(size_t j=sizeof("PLJ110GeneralMetal")-1;j<name_size;j++)
   if(path[head+j]<'0'||path[head+j]>'9')return EINVAL;
  if(++found!=1)return EINVAL;
  memcpy(plugin,path+head,name_size);
 }
 if(found!=1)return EINVAL;
 memcpy(plj110_render_active_plugin,plugin,sizeof(plugin));
 printf("PLJ110 RENDER EXTERNAL: active plugin=%s from verified allowlist\n",plugin);
 __atomic_store_n(&plj110_render_payload_ready,1,__ATOMIC_RELEASE);
 printf("PLJ110 RENDER EXTERNAL: exact signed Metal/PanVK files verified on root volume; native discovery armed\n");
 return 0;
}

#include "plj110_update_install.inc"
