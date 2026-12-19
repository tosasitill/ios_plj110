/* PLJ110/iOS16 adaptation of sheng's user-app / platform separation.
 * No trust-cache-v2 or SPTM transplant: PLJ110 already has its own non-enforcing
 * AMFI policy. Ordinary user apps must not inherit the blanket system-platform
 * designation (including hardened platform exception-port restrictions).
 * No new root writes, Apple executable patches or fabricated pairing state.
 */
extern int plj110_early_is(void);
extern int plj110_arg(const char *, int);
static int plj110_appsync_enabled(void);   /* plj110_appsync_env.inc */
static bool
plj110_appsync_user_path(const char *path)
{
    if (!path) return false;
    const char *part;
    if (!strncmp(path, "/private/var/", 13)) part = path + 13;
    else if (!strncmp(path, "/var/", 5)) part = path + 5;
    else return false;
    bool bundle = false;
    const char *end;
    while ((end = strchr(part, '/')) != NULL) {
        size_t n = (size_t)(end - part);
        if (!n || (n == 1 && part[0] == '.') ||
            (n == 2 && part[0] == '.' && part[1] == '.')) return false;
        if (n > 4 && !memcmp(end - 4, ".app", 4) && end[1]) bundle = true;
        part = end + 1;
    }
    return bundle && part[0] && strcmp(part, ".") && strcmp(part, "..");
}

static void plj110_bridge_relax_csflags_early(struct image_params *);
static bool
plj110_appsync_user_exec(struct image_params *imgp)
{
    plj110_bridge_relax_csflags_early(imgp);
    if (!plj110_appsync_enabled() || !imgp->ip_vp) return false;
    int length = MAXPATHLEN;
    char *path = kalloc_data(MAXPATHLEN, Z_WAITOK);
    if (!path) return false;
    bool user = !vn_getpath(imgp->ip_vp, path, &length) && plj110_appsync_user_path(path);
    kfree_data(path, MAXPATHLEN);
    return user;
}

/* Bridge targets (stock bluetoothd / MobileSafari) carry
 * CS_RESTRICT|CS_REQUIRE_LV|CS_FORCED_LV, so dyld silently ignores the
 * DYLD_INSERT_LIBRARIES our exec-env hooks append and library
 * validation would reject the ad-hoc bridge dylibs: constructors never
 * ran (chip stayed BCM_4399, Safari hook never installed). Clear just
 * those bits for just those two executables, default on, same boot-arg
 * opt-outs as the bridges. Called from exec_mach_imgact (via
 * plj110_appsync_user_exec) after ip_csflags are set from the signature. */
static void
plj110_bridge_relax_csflags_early(struct image_params *imgp)
{
    if (!plj110_early_is()) return;
    const char *exe = imgp->ip_strings + 16 /* strlen("executable_path=") */;
    bool target = false;
    if (!strcmp(exe, "/usr/sbin/bluetoothd") &&
        plj110_arg("plj110_bt_vendor", 1) != 0)
        target = true;
    size_t exe_len = strlen(exe);
    static const char suffix[] = "/MobileSafari.app/MobileSafari";
    if (exe_len >= sizeof(suffix) - 1 &&
        !strcmp(exe + exe_len - (sizeof(suffix) - 1), suffix) &&
        plj110_arg("plj110_safari_asset", 1) != 0)
        target = true;
    /* 0076-plj110-owner-compat-inject.patch targets: dyld silently ignores
     * DYLD_INSERT_LIBRARIES on platform binaries with CS_RESTRICT or
     * library validation bits still set. */
    if (!target && plj110_arg("plj110_apple_auth", 1) != 0 &&
        plj110_arg("ios-auth-compat", 1) != 0) {
        static const char *const kIosAuthNames[] = {
            "akd", "accountsd", "appleaccountd", "Preferences", "ind",
            "familycircled", "cdpd", "cloudd", "bird", "cloudphotod",
            "photolibraryd", "dataaccessd", "calaccessd", "com.apple.sbd",
            "ProtectedCloudKeySyncing", "apsd", "identityservicesd",
            "appstored", "AppStore", "itunesstored", "nsurlsessiond",
            "ckdiscretionaryd", "rapportd",
        };
        const char *base = strrchr(exe, '/');
        base = base ? base + 1 : exe;
        for (size_t i = 0; i < sizeof(kIosAuthNames) / sizeof(kIosAuthNames[0]); i++) {
            if (!strcmp(base, kIosAuthNames[i])) {
                target = true;
                break;
            }
        }
    }
    if (!target) return;
    uint32_t before = imgp->ip_csflags;
    imgp->ip_csflags &= ~(CS_RESTRICT | CS_REQUIRE_LV | CS_FORCED_LV);
    printf("PLJ110 BRIDGE: %s csflags 0x%x -> 0x%x (restrict/LV cleared for DYLD insert)\n",
           exe, before, imgp->ip_csflags);
}
