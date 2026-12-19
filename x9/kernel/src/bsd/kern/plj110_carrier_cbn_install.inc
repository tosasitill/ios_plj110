/* Add the original CBN bundle before PID1 execs launchd. Existing CMCC and
 * conflicting files/links are never replaced. No loader/signature/identity patch.
 * A partial install does not publish the MCCMNC alias or claim success. */
#include "../../../generated/plj110_carrier_cbn.inc"
static int plj110_cbn_install_verified;
#if PLJ110_CBN_PRESENT
static int plj110_cbn_alias(proc_t p,user_addr_t scratch,user_addr_t end,int create)
{
 static const char path[]="/System/Library/Carrier Bundles/iPhone/46015";
 static const char target[]="CBN_cn.bundle";
 if(scratch>end||sizeof(path)+sizeof(target)+64>end-scratch)return E2BIG;
 user_addr_t buffer=scratch+sizeof(path);
 int error=copyout(path,scratch,sizeof(path));if(error)return error;
 int32_t rv=0;
 struct readlink_args read_request={.path=scratch,.buf=buffer,.count=64};
 error=readlink(p,&read_request,&rv);
 if(!error){
  char current[64];
  if(rv!=(int32_t)(sizeof(target)-1))return EEXIST;
  error=copyin(buffer,current,(size_t)rv);if(error)return error;
  return memcmp(current,target,sizeof(target)-1)?EEXIST:0;
 }
 if(error!=ENOENT)return error;
 if(create==2)return ENOENT;
 if(!create)return 0;
 error=copyout(target,buffer,sizeof(target));if(error)return error;
 struct symlink_args link_request={.path=buffer,.link=scratch};
 error=symlink(p,&link_request,&rv);
 if(error&&error!=EEXIST)return error;
 return plj110_cbn_alias(p,scratch,end,2);
}
static int plj110_cbn_install(proc_t p,user_addr_t scratch,user_addr_t end)
{
 plj110_cbn_install_verified=0;
 if(!plj110_early_is()||plj110_arg("plj110_bb",0)!=1||plj110_arg("plj110_carrier_cbn",1)!=1||proc_getpid(p)!=1)return 0;
 if(!plj110_ufs_root_active()||!plj110_ufs_root_writable())return EROFS;
 if((size_t)(plj110_cbn_pack_end-plj110_cbn_pack)!=PLJ110_CBN_PACK_BYTES)return EINVAL;
 int error=plj110_cbn_alias(p,scratch,end,0);if(error)return error;
 unsigned created=0,kept=0;
 for(unsigned i=0;i<sizeof(plj110_cbn_files)/sizeof(plj110_cbn_files[0]);i++){
  const struct plj110_cbn_file *file=&plj110_cbn_files[i];
  if(file->offset>PLJ110_CBN_PACK_BYTES||file->bytes>PLJ110_CBN_PACK_BYTES-file->offset)return EINVAL;
  const uint8_t *data=plj110_cbn_pack+file->offset;uint8_t sha[32];SHA256_CTX hash;
  SHA256_Init(&hash);SHA256_Update(&hash,data,file->bytes);SHA256_Final(sha,&hash);
  if(memcmp(sha,file->sha,32))return EIO;
  char parent[256];size_t n=strlen(file->path);if(n>=sizeof(parent))return E2BIG;
  memcpy(parent,file->path,n+1);char *slash=strrchr(parent,'/');if(!slash)return EINVAL;*slash=0;
  error=plj110_bbfw_directory(p,scratch,end,parent);if(error)return error;
  int made=0;error=plj110_bbfw_write(p,scratch,end,file->path,data,file->bytes,file->sha,&made);
  if(error){printf("PLJ110 CBN: file %u conflict/write errno=%d; alias not published\n",i,error);return error;}
  error=plj110_bbfw_equal(file->path,file->sha,file->bytes);if(error)return error;
  created+=(unsigned)made;kept+=(unsigned)!made;
 }
 error=plj110_cbn_alias(p,scratch,end,1);
 if(!error)plj110_cbn_install_verified=1;
 if(!error)printf("PLJ110 CBN: original 54.1.0 bundle/IPCC verified created=%u kept=%u; 46015 alias ready (D22 original overrides)\n",created,kept);
 return error;
}
#else
static int plj110_cbn_install(proc_t p __unused,user_addr_t scratch __unused,user_addr_t end __unused){return 0;}
#endif
