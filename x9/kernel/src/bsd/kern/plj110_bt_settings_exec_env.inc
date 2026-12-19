/* Default-off Preferences diagnostic; exact embedded bytes and existing injection chains are preserved. */
#define PLJ110_BT_SETTINGS_DIAG_PATH "/usr/lib/PLJ110SettingsBTDiag.dylib"

static int plj110_bt_settings_diag_installed(void)
{
#if PLJ110_BT_ROOT_PRESENT
    for(size_t i=0;i<sizeof(plj110_btr_files)/sizeof(plj110_btr_files[0]);i++)
        if(!strcmp(plj110_btr_files[i].path,PLJ110_BT_SETTINGS_DIAG_PATH))
            return plj110_btr_check(PLJ110_BT_SETTINGS_DIAG_PATH,plj110_btr_files[i].bytes,
                                plj110_btr_files[i].sha,plj110_btr_files[i].mode);
    return ENOENT;
#else
    return ENOENT;
#endif
}

static int plj110_bt_settings_exec_env(struct image_params *imgp,int ptr_size)
{
    if(!sweet_early_is_x9() || sweet_x9_arg("plj110_bt_settings_diag",0)!=1)return 0;
    if(strcmp(imgp->ip_strings+strlen(EXECUTABLE_KEY),
              "/Applications/Preferences.app/Preferences"))return 0;
    const char *s=imgp->ip_endargv;
    for(int i=0;i<imgp->ip_envc;i++,s+=strlen(s)+1) {
        if(!strncmp(s,"DYLD_INSERT_LIBRARIES=",22) ||
           !strncmp(s,"PLJ110_BT_SETTINGS_DIAG=",23)) {
            printf("PLJ110 BT SETTINGS: existing environment kept; diagnostic skipped\n");
            return 0;
        }
    }
    int error=plj110_bt_settings_diag_installed();
    if(error) {
        printf("PLJ110 BT SETTINGS: installed diagnostic rejected errno=%d; Preferences left unmodified\n",error);
        return 0;
    }
    static const char enable[]="PLJ110_BT_SETTINGS_DIAG=1";
    static const char inject[]="DYLD_INSERT_LIBRARIES=" PLJ110_BT_SETTINGS_DIAG_PATH;
    size_t required=sizeof(enable)+sizeof(inject)+2*(size_t)ptr_size;
    if(imgp->ip_argspace<required)return E2BIG;
    error=exec_add_user_string(imgp,CAST_USER_ADDR_T(enable),UIO_SYSSPACE,TRUE);
    if(error)return error;
    imgp->ip_argspace-=ptr_size;imgp->ip_envc++;
    error=exec_add_user_string(imgp,CAST_USER_ADDR_T(inject),UIO_SYSSPACE,TRUE);
    if(error)return error;
    imgp->ip_argspace-=ptr_size;imgp->ip_envc++;
    printf("PLJ110 BT SETTINGS: hash-verified Preferences diagnostic appended\n");
    return 0;
}
