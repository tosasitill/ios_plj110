/* PLJ110 update mailbox consumer. Built-in exact manifest is the authority; the
 * mailbox never selects paths, permissions, code identities or lengths. */
extern int plj110_update_read(uint64_t,void *,size_t);
extern boolean_t plj110_ufs_root_writable(void);
static int plj110_update_hash(const struct PLJ110ExternalFile *file) {
 SHA256_CTX h;uint8_t b[4096],sum[32];SHA256_Init(&h);
 for(uint64_t off=0;off<file->bytes;) {
  size_t n=file->bytes-off<sizeof(b)?(size_t)(file->bytes-off):sizeof(b);
  int e=plj110_update_read(file->offset+off,b,n);if(e)return e;
  SHA256_Update(&h,b,n);off+=n;
 }
 SHA256_Final(sum,&h);return memcmp(sum,file->sha256,32)?EINVAL:0;
}
static int plj110_update_directory(proc_t p,user_addr_t scratch,user_addr_t end,const char *path) {
 size_t n=strlen(path)+1;if(scratch>end||n>end-scratch)return E2BIG;
 int e=copyout(path,scratch,n);if(e)return e;int32_t rv=0;
 struct mkdir_args m={.path=scratch,.mode=0755};e=mkdir(p,&m,&rv);if(e&&e!=EEXIST)return e;
 vnode_t vp=NULLVP;e=vnode_lookup(path,VNODE_LOOKUP_NOFOLLOW,&vp,vfs_context_kernel());
 if(e)return e;bool valid=vnode_isdir(vp);vnode_put(vp);return valid?0:ENOTDIR;
}
/* Hash an already-published file and compare it with the manifest entry:
 * 0 = identical (keep it), EINVAL = differs or unreadable (replace it).
 * Reads go through the syscall path with the same scratch layout as the
 * writer below (path at scratch, 4 KiB I/O buffer at scratch+n). */
static int plj110_update_file_hash(proc_t p,user_addr_t scratch,user_size_t n,
 user_addr_t end,const struct PLJ110ExternalFile *f) {
 (void)end;
 SHA256_CTX h;uint8_t b[4096],sum[32];SHA256_Init(&h);
 int32_t rv=0;
 struct open_args o={.path=scratch,.flags=O_RDONLY|O_NOFOLLOW,.mode=0};
 int e=open(p,&o,&rv);if(e)return EINVAL;
 int fd=rv;
 for(uint64_t off=0;off<f->bytes;) {
  size_t count=f->bytes-off<sizeof(b)?(size_t)(f->bytes-off):sizeof(b);
  struct read_args rd={.fd=fd,.cbuf=scratch+n,.nbyte=count};
  user_ssize_t got=0;e=read(p,&rd,&got);
  if(!e&&got!=(user_ssize_t)count)e=EINVAL;   /* short file: replace */
  if(!e)e=copyin(scratch+n,b,count);
  if(e){struct close_args c={.fd=fd};sys_close(p,&c,&rv);return EINVAL;}
  SHA256_Update(&h,b,count);off+=count;
 }
 struct close_args c={.fd=fd};int ce=sys_close(p,&c,&rv);(void)ce;
 SHA256_Final(sum,&h);return memcmp(sum,f->sha256,32)?EINVAL:0;
}
static int plj110_update_file(proc_t p,user_addr_t scratch,user_addr_t end,const struct PLJ110ExternalFile *f) {
 vnode_t v=NULLVP;
 char tmp[512];
 int32_t rv=0;
 int e,len;
 size_t n,destlen;
 static const char exclave[]="/private/preboot/Cryptexes/ExclaveOS/";
 bool preserve=!strncmp(f->path,exclave,sizeof(exclave)-1);
 if(!plj110_render_external_check(f))return 0;
 len=snprintf(tmp,sizeof(tmp),"%s.plj110-update-tmp",f->path);
 if(len<0||(size_t)len>=(size_t)sizeof(tmp))return E2BIG;
 n=(size_t)len+1;if(scratch>end||n+4096>end-scratch)return E2BIG;
 e=copyout(f->path,scratch,n);if(e)return e;
 /* rev252cn: a published file whose bytes already match the manifest is
  * kept (idempotent reinstall); one that differs is replaced. This runs at
  * PID1, before any plugin process exists, and the caller re-verifies every
  * published file before discovery, so replacement cannot disturb anyone. */
 e=vnode_lookup(f->path,VNODE_LOOKUP_NOFOLLOW,&v,vfs_context_kernel());
 if(!e) {
  vnode_put(v);
  /* Exact matches already returned above. Preserve any pre-existing
   * ExclaveOS files or symlinks instead of replacing vendor data. */
  if(preserve)return EEXIST;
  int he=plj110_update_file_hash(p,scratch,n,end,f);
  if(he==0)return 0;
  if(he!=EINVAL)return he;
 }else if(e!=ENOENT)return e;
 e=copyout(tmp,scratch,n);if(e)return e;
 e=vnode_lookup(tmp,VNODE_LOOKUP_NOFOLLOW,&v,vfs_context_kernel());
 if(!e){bool regular=vnode_isreg(v);vnode_put(v);if(!regular)return EEXIST;
  struct unlink_args u={.path=scratch};e=unlink(p,&u,&rv);if(e)return e;
 }else if(e!=ENOENT)return e;
 struct open_args o={.path=scratch,.flags=O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,.mode=f->mode};
 e=open(p,&o,&rv);if(e)return e;int fd=rv;
 struct fchmod_args chmod_request={.fd=fd,.mode=f->mode};e=fchmod(p,&chmod_request,&rv);
 const size_t chunk=4096;uint8_t *b=e?NULL:kalloc_data(chunk,Z_WAITOK);if(!e&&!b)e=ENOMEM; /* heap: APFS stack depth (465) */
 for(uint64_t off=0;!e&&off<f->bytes;) {
  size_t count=f->bytes-off<chunk?(size_t)(f->bytes-off):chunk;
  e=plj110_update_read(f->offset+off,b,count);if(e)break;
  e=copyout(b,scratch+n,count);if(e)break;user_ssize_t wrote=0;
  struct write_args wr={.fd=fd,.cbuf=scratch+n,.nbyte=count};e=write(p,&wr,&wrote);
  if(!e&&wrote!=(user_ssize_t)count)e=EIO;off+=count;
 }
 if(b)kfree_data(b,chunk);
 if(!e){struct fsync_args sync_request={.fd=fd};e=fsync(p,&sync_request,&rv);}
 struct close_args close_request={.fd=fd};int close_error=sys_close(p,&close_request,&rv);if(!e)e=close_error;
 if(e)return e;
 /* A stale target whose bytes differed was decided above: unlink it here so
  * the hard link below can publish the fresh copy. PID1 ordering unchanged. */
 if(!preserve&&vnode_lookup(f->path,VNODE_LOOKUP_NOFOLLOW,&v,vfs_context_kernel())==0) {
  vnode_put(v);
  destlen=strlen(f->path)+1;if(scratch>end||n+destlen>end-scratch)return E2BIG;
  e=copyout(f->path,scratch+n,destlen);if(e)return e;
  struct unlink_args u2={.path=scratch+n};e=unlink(p,&u2,&rv);if(e)return e;
 }
 destlen=strlen(f->path)+1;if(scratch>end||n+destlen>end-scratch)return E2BIG;
 e=copyout(f->path,scratch+n,destlen);if(e)return e;
 struct link_args link_request={.path=scratch,.link=scratch+n};e=link(p,&link_request,&rv);if(e)return e;
 struct unlink_args unlink_request={.path=scratch};e=unlink(p,&unlink_request,&rv);if(e)return e;
 return 0; /* The caller verifies every published file before discovery. */
}
static int plj110_update_install(proc_t p,user_addr_t scratch,user_addr_t end) {
 if(!plj110_ufs_root_writable()||!proc_is64bit(p))return EINVAL;
 uint8_t header[40];int e=plj110_update_read(0,header,sizeof(header));if(e)return e;
 if(memcmp(header,"PLJ110UPD001",8)||memcmp(header+8,plj110_update_identity,32))return ENOENT;
 /* Verify the complete input before mutating the filesystem. */
 for(unsigned i=0;i<sizeof(plj110_external_files)/sizeof(plj110_external_files[0]);i++) {
  e=plj110_update_hash(&plj110_external_files[i]);if(e){printf("PLJ110 UPDATE: payload hash mismatch file=%u errno=%d\n",i,e);return e;}
 }
 for(unsigned i=0;i<sizeof(plj110_update_dirs)/sizeof(plj110_update_dirs[0]);i++) {
  e=plj110_update_directory(p,scratch,end,plj110_update_dirs[i]);if(e)return e;
 }
 for(unsigned i=0;i<sizeof(plj110_external_files)/sizeof(plj110_external_files[0]);i++) {
  const struct PLJ110ExternalFile *file=&plj110_external_files[i];
  e=plj110_update_file(p,scratch,end,file);
  if(e){printf("PLJ110 UPDATE: install error file=%u errno=%d\n",i,e);return e;}
 }
 printf("PLJ110 UPDATE: payload installed and verified from reserved mailbox\n");return 0;
}
