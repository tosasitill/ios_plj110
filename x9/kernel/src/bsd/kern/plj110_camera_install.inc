/* Hash-addressed own/MIT library, not an Apple/launchd/cache replacement.
 * plj110_camera=1 never writes root files. =2 explicitly enables this install
 * and exec-time injection; it still cannot make an absent platform ready. */
#include "../../../generated/plj110_camera_bridge.inc"
static bool plj110_camera_bridge_installed;
static const char *plj110_camera_exec_library(void)
{
    if(!plj110_early_is() || plj110_arg("plj110_camera",0)!=2 ||
       !__atomic_load_n(&plj110_camera_bridge_installed,__ATOMIC_ACQUIRE))return NULL;
    if(plj110_bbfw_equal(PLJ110_CAMERA_BRIDGE_PATH,plj110_camera_bridge_sha,sizeof(plj110_camera_bridge_data)))return NULL;
    return PLJ110_CAMERA_BRIDGE_PATH;
}
static int plj110_camera_install(proc_t p,user_addr_t scratch,user_addr_t end)
{
    if(!plj110_early_is() || plj110_arg("plj110_camera",0)!=2 || proc_getpid(p)!=1)return 0;
    if(!plj110_ufs_root_active() || !plj110_ufs_root_writable())return EROFS;
    int e=plj110_bbfw_directory(p,scratch,end,"/private/var/plj110/camera");if(e)return e;
    int created=0;
    e=plj110_bbfw_write(p,scratch,end,PLJ110_CAMERA_BRIDGE_PATH,plj110_camera_bridge_data,
                   sizeof(plj110_camera_bridge_data),plj110_camera_bridge_sha,&created);
    if(!e)e=plj110_bbfw_equal(PLJ110_CAMERA_BRIDGE_PATH,plj110_camera_bridge_sha,sizeof(plj110_camera_bridge_data));
    if(!e)__atomic_store_n(&plj110_camera_bridge_installed,true,__ATOMIC_RELEASE);
    printf("PLJ110 CAMERA: own-code bridge install created=%d errno=%d\n",created,e);return e;
}
static int plj110_camera_exec_env(struct image_params *imgp,int ptr_size)
{
    if(strcmp(imgp->ip_strings+strlen(EXECUTABLE_KEY),"/usr/sbin/mediaserverd"))return 0;
    const char *library=plj110_camera_exec_library();if(!library)return 0;
    const char *s=imgp->ip_endargv;
    for(int i=0;i<imgp->ip_envc;i++,s+=strlen(s)+1)
        if(!strncmp(s,"DYLD_INSERT_LIBRARIES=",22)) {
            printf("PLJ110 CAMERA: existing injection chain preserved\n");return 0;
        }
    static const char env[]="DYLD_INSERT_LIBRARIES=" PLJ110_CAMERA_BRIDGE_PATH;
    if(imgp->ip_argspace<sizeof(env)+(size_t)ptr_size)return E2BIG;
    int e=exec_add_user_string(imgp,CAST_USER_ADDR_T(env),UIO_SYSSPACE,TRUE);
    if(!e){imgp->ip_argspace-=ptr_size;imgp->ip_envc++;
        printf("PLJ110 CAMERA: mediaserverd bridge environment appended (capability remains hardware-gated)\n");}
    return e;
}
