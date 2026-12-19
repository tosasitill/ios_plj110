/* 24A446 Safari asset bridge (PLJ110SafariAsset): own-code dylib, PID1
 * installs embedded bytes, exec hook injects into stock MobileSafari only
 * after size+SHA256 verification (AppSync pattern). Default on;
 * plj110_safari_asset=0 or env PLJ110_SAFARI_ASSET=0 disables. No Apple file rewritten,
 * no vendor success faked: bridge hooks retry on dyld image-add
 * until SafariCore/MobileSafari are mapped (lazy framework load). */
#if __has_include("../../../generated/plj110_safari_asset.inc")
#pragma clang section rodata="__DATA,__plj110fw"
#include "../../../generated/plj110_safari_asset.inc"
#pragma clang section rodata=""
#endif
#ifndef PLJ110_SAFARI_ASSET_READY
#define PLJ110_SAFARI_ASSET_READY 0
#endif
#if PLJ110_SAFARI_ASSET_READY
static bool plj110_safari_asset_installed;
static int plj110_safari_asset_enabled(void)
{
    return plj110_early_is() && plj110_arg("plj110_safari_asset", 1) != 0;
}
static int plj110_safari_asset_install(proc_t p, user_addr_t scratch, user_addr_t end)
{
    if (!plj110_safari_asset_enabled() || proc_getpid(p) != 1) return 0;
    if (!plj110_ufs_root_active() || !plj110_ufs_root_writable()) return EROFS;
    int e = plj110_bbfw_directory(p, scratch, end, "/private/var/plj110/safari/24A446/lib");
    if (e) return e;
    int created = 0;
    e = plj110_bbfw_write_own(p, scratch, end, PLJ110_SAFARI_ASSET_LIBRARY,
                      plj110_safari_asset_data, plj110_safari_asset_bytes,
                      plj110_safari_asset_sha, &created);
    if (!e) e = plj110_bbfw_equal(PLJ110_SAFARI_ASSET_LIBRARY, plj110_safari_asset_sha,
                              plj110_safari_asset_bytes);
    if (!e) __atomic_store_n(&plj110_safari_asset_installed, true, __ATOMIC_RELEASE);
    printf("PLJ110 SAFARI ASSET: bridge install created=%d errno=%d\n", created, e);
    return e;
}
static int plj110_safari_asset_exec_env(struct image_params *imgp, int ptr_size)
{
    if (!plj110_safari_asset_enabled() ||
        !__atomic_load_n(&plj110_safari_asset_installed, __ATOMIC_ACQUIRE)) return 0;
    const char *exe = imgp->ip_strings + strlen(EXECUTABLE_KEY);
    size_t exe_len = strlen(exe);
    static const char suffix[] = "/MobileSafari.app/MobileSafari";
    if (exe_len < sizeof(suffix) - 1 ||
        strcmp(exe + exe_len - (sizeof(suffix) - 1), suffix))
        return 0;
    const char *s = imgp->ip_endargv;
    for (int i = 0; i < imgp->ip_envc; i++, s += strlen(s) + 1)
        if (!strncmp(s, "PLJ110_SAFARI_ASSET=", 20)) {
            printf("PLJ110 SAFARI ASSET: existing environment kept; bridge skipped\n");
            return 0;
        }
    if (plj110_bbfw_equal(PLJ110_SAFARI_ASSET_LIBRARY, plj110_safari_asset_sha,
                      plj110_safari_asset_bytes)) {
        printf("PLJ110 SAFARI ASSET: installed bridge rejected; MobileSafari unmodified\n");
        return 0;
    }
    /* Merge into an existing DYLD_INSERT_LIBRARIES chain (AppSync etc.)
     * instead of skipping: skipping silently dropped the bridge whenever
     * another own-code hook ran first. */
    int merged = plj110_ui_env_append_path(imgp->ip_endargv, &imgp->ip_strendp,
        &imgp->ip_envc, &imgp->ip_strspace, &imgp->ip_argspace,
        (size_t)ptr_size, "DYLD_INSERT_LIBRARIES=", PLJ110_SAFARI_ASSET_LIBRARY);
    if (merged == 0)
        printf("PLJ110 SAFARI ASSET: hash-verified bridge merged into MobileSafari\n");
    else if (merged == 1)
        printf("PLJ110 SAFARI ASSET: bridge already present in injection chain\n");
    else
        printf("PLJ110 SAFARI ASSET: injection chain malformed or full; unmodified\n");
    return 0;
}
#else
static int plj110_safari_asset_install(proc_t p, user_addr_t s, user_addr_t e)
{ (void)p; (void)s; (void)e; return 0; }
static int plj110_safari_asset_exec_env(struct image_params *i, int n)
{ (void)i; (void)n; return 0; }
#endif

/* dyld silently ignores DYLD_INSERT_LIBRARIES (and library validation
 * rejects the ad-hoc bridge) when the main executable carries
 * CS_RESTRICT | CS_REQUIRE_LV | CS_FORCED_LV -- both stock bluetoothd
 * and MobileSafari do, which is why the appended bridges never ran
 * their constructors (chip stayed BCM_4399, no hook log). Clear just
 * those bits, only for the two bridge targets and only when the
 * corresponding hash-verified bridge is installed. Called from
 * process_signature() after imgact/AMFI have set ip_csflags, before
 * proc_csflags_update() publishes them to csops/dyld. */
static void plj110_bridge_relax_csflags(struct image_params *imgp)
{
    const char *exe = imgp->ip_strings + strlen(EXECUTABLE_KEY);
    bool target = false;
#if PLJ110_BT_VENDOR27_READY
    if (!strcmp(exe, "/usr/sbin/bluetoothd") && plj110_bt_vendor27_enabled() &&
        __atomic_load_n(&plj110_bt_vendor27_installed, __ATOMIC_ACQUIRE))
        target = true;
#endif
#if PLJ110_SAFARI_ASSET_READY
    {
        size_t exe_len = strlen(exe);
        static const char suffix[] = "/MobileSafari.app/MobileSafari";
        if (exe_len >= sizeof(suffix) - 1 &&
            !strcmp(exe + exe_len - (sizeof(suffix) - 1), suffix) &&
            plj110_safari_asset_enabled() &&
            __atomic_load_n(&plj110_safari_asset_installed, __ATOMIC_ACQUIRE))
            target = true;
    }
#endif
    if (!target) return;
    uint32_t before = imgp->ip_csflags;
    imgp->ip_csflags &= ~(CS_RESTRICT | CS_REQUIRE_LV | CS_FORCED_LV);
    printf("PLJ110 BRIDGE: %s csflags 0x%x -> 0x%x (restrict/LV cleared for DYLD insert)\n",
           exe, before, imgp->ip_csflags);
}
