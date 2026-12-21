/* Hash-addressed own code, opt-in only. No Apple executable/cache/plist
 * replacement. Preserve caller-supplied DYLD chains; no duplicate env key. */
#include "../../../generated/plj110_motion_bridge.inc"
static bool plj110_motion_bridge_installed;
static int plj110_motion_mode(void)
{
 /* Sensors default on via board defaults, but this bridge is an iOS 16
  * backboardd DYLD adapter: only an explicit boot token may inject it.
  * Default-on motion on iOS 27 must not load an iOS 16 dylib. */
 int mode=0;
 if (PE_parse_boot_argn("plj110_motion",&mode,sizeof(mode))) return mode;
 return (plj110_arg("plj110s",0)&16)?3:0;
}
static int plj110_motion_install(proc_t p,user_addr_t scratch,user_addr_t end)
{
 if (!plj110_early_is() || plj110_motion_mode()!=3 || proc_getpid(p)!=1) return 0;
 if (!plj110_ufs_root_active() || !plj110_ufs_root_writable()) return EROFS;
 int e=plj110_bbfw_directory(p,scratch,end,"/private/var/plj110/motion");if(e)return e;
 int created=0;
 e=plj110_bbfw_write(p,scratch,end,PLJ110_MOTION_BRIDGE_PATH,plj110_motion_bridge_data,
     sizeof(plj110_motion_bridge_data),plj110_motion_bridge_sha,&created);
 if (!e) e=plj110_bbfw_equal(PLJ110_MOTION_BRIDGE_PATH,plj110_motion_bridge_sha,sizeof(plj110_motion_bridge_data));
 if (!e) __atomic_store_n(&plj110_motion_bridge_installed,true,__ATOMIC_RELEASE);
 printf("PLJ110 MOTION: own-code bridge install created=%d errno=%d\n",created,e);return e;
}
static int plj110_motion_exec_env(struct image_params *imgp,int ptr_size)
{
 if (!plj110_early_is() || plj110_motion_mode()!=3 ||
     !__atomic_load_n(&plj110_motion_bridge_installed,__ATOMIC_ACQUIRE) ||
     strcmp(imgp->ip_strings+strlen(EXECUTABLE_KEY),"/usr/libexec/backboardd")) return 0;
 const char *s=imgp->ip_endargv;
 for (int i=0;i<imgp->ip_envc;i++,s+=strlen(s)+1)
  if (!strncmp(s,"DYLD_INSERT_LIBRARIES=",22)) {
   printf("PLJ110 MOTION: existing injection chain preserved; bridge not appended\n");return 0;
  }
 if (plj110_bbfw_equal(PLJ110_MOTION_BRIDGE_PATH,plj110_motion_bridge_sha,sizeof(plj110_motion_bridge_data))) return 0;
 static const char env[]="DYLD_INSERT_LIBRARIES=" PLJ110_MOTION_BRIDGE_PATH;
 if (imgp->ip_argspace<sizeof(env)+(size_t)ptr_size) return E2BIG;
 int e=exec_add_user_string(imgp,CAST_USER_ADDR_T(env),UIO_SYSSPACE,TRUE);
 if (!e) {
  imgp->ip_argspace-=ptr_size;imgp->ip_envc++;
  printf("PLJ110 MOTION: backboardd orientation adapter environment appended\n");
 }
 return e;
}
