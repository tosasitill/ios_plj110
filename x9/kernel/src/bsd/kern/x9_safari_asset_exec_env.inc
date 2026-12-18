/* 24A446 Safari asset bridge (X9SafariAsset): own-code dylib, PID1
 * installs embedded bytes, exec hook injects into stock MobileSafari only
 * after size+SHA256 verification (AppSync pattern). Default on;
 * x9_safari_asset=0 or env X9_SAFARI_ASSET=0 disables. No Apple file rewritten,
 * no vendor success faked: ASAssetQuery startQuery moved off main thread. */
#if __has_include("../../../generated/x9_safari_asset.inc")
#pragma clang section rodata="__DATA,__x9fw"
#include "../../../generated/x9_safari_asset.inc"
#pragma clang section rodata=""
#endif
#ifndef X9_SAFARI_ASSET_READY
#define X9_SAFARI_ASSET_READY 0
#endif
#if X9_SAFARI_ASSET_READY
static bool x9_safari_asset_installed;
static int x9_safari_asset_enabled(void)
{
    return sweet_early_is_x9() && sweet_x9_arg("x9_safari_asset", 1) != 0;
}
static int x9_safari_asset_install(proc_t p, user_addr_t scratch, user_addr_t end)
{
    if (!x9_safari_asset_enabled() || proc_getpid(p) != 1) return 0;
    if (!sweet_x9_ufs_root_active() || !sweet_x9_ufs_root_writable()) return EROFS;
    int e = x9_bbfw_directory(p, scratch, end, "/private/var/x9/safari/24A446/lib");
    if (e) return e;
    int created = 0;
    e = x9_bbfw_write_own(p, scratch, end, X9_SAFARI_ASSET_LIBRARY,
                      x9_safari_asset_data, x9_safari_asset_bytes,
                      x9_safari_asset_sha, &created);
    if (!e) e = x9_bbfw_equal(X9_SAFARI_ASSET_LIBRARY, x9_safari_asset_sha,
                              x9_safari_asset_bytes);
    if (!e) __atomic_store_n(&x9_safari_asset_installed, true, __ATOMIC_RELEASE);
    printf("X9 SAFARI ASSET: bridge install created=%d errno=%d\n", created, e);
    return e;
}
static int x9_safari_asset_exec_env(struct image_params *imgp, int ptr_size)
{
    if (!x9_safari_asset_enabled() ||
        !__atomic_load_n(&x9_safari_asset_installed, __ATOMIC_ACQUIRE)) return 0;
    const char *exe = imgp->ip_strings + strlen(EXECUTABLE_KEY);
    size_t exe_len = strlen(exe);
    static const char suffix[] = "/MobileSafari.app/MobileSafari";
    if (exe_len < sizeof(suffix) - 1 ||
        strcmp(exe + exe_len - (sizeof(suffix) - 1), suffix))
        return 0;
    const char *s = imgp->ip_endargv;
    for (int i = 0; i < imgp->ip_envc; i++, s += strlen(s) + 1)
        if (!strncmp(s, "X9_SAFARI_ASSET=", 13)) {
            printf("X9 SAFARI ASSET: existing environment kept; bridge skipped\n");
            return 0;
        }
    if (x9_bbfw_equal(X9_SAFARI_ASSET_LIBRARY, x9_safari_asset_sha,
                      x9_safari_asset_bytes)) {
        printf("X9 SAFARI ASSET: installed bridge rejected; MobileSafari unmodified\n");
        return 0;
    }
    /* Merge into an existing DYLD_INSERT_LIBRARIES chain (AppSync etc.)
     * instead of skipping: skipping silently dropped the bridge whenever
     * another own-code hook ran first. */
    int merged = x9_ui_env_append_path(imgp->ip_endargv, &imgp->ip_strendp,
        &imgp->ip_envc, &imgp->ip_strspace, &imgp->ip_argspace,
        (size_t)ptr_size, "DYLD_INSERT_LIBRARIES=", X9_SAFARI_ASSET_LIBRARY);
    if (merged == 0)
        printf("X9 SAFARI ASSET: hash-verified bridge merged into MobileSafari\n");
    else if (merged == 1)
        printf("X9 SAFARI ASSET: bridge already present in injection chain\n");
    else
        printf("X9 SAFARI ASSET: injection chain malformed or full; unmodified\n");
    return 0;
}
#else
static int x9_safari_asset_install(proc_t p, user_addr_t s, user_addr_t e)
{ (void)p; (void)s; (void)e; return 0; }
static int x9_safari_asset_exec_env(struct image_params *i, int n)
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
static void x9_bridge_relax_csflags(struct image_params *imgp)
{
    const char *exe = imgp->ip_strings + strlen(EXECUTABLE_KEY);
    bool target = false;
#if X9_BT_VENDOR27_READY
    if (!strcmp(exe, "/usr/sbin/bluetoothd") && x9_bt_vendor27_enabled() &&
        __atomic_load_n(&x9_bt_vendor27_installed, __ATOMIC_ACQUIRE))
        target = true;
#endif
#if X9_SAFARI_ASSET_READY
    {
        size_t exe_len = strlen(exe);
        static const char suffix[] = "/MobileSafari.app/MobileSafari";
        if (exe_len >= sizeof(suffix) - 1 &&
            !strcmp(exe + exe_len - (sizeof(suffix) - 1), suffix) &&
            x9_safari_asset_enabled() &&
            __atomic_load_n(&x9_safari_asset_installed, __ATOMIC_ACQUIRE))
            target = true;
    }
#endif
    if (!target) return;
    uint32_t before = imgp->ip_csflags;
    imgp->ip_csflags &= ~(CS_RESTRICT | CS_REQUIRE_LV | CS_FORCED_LV);
    printf("X9 BRIDGE: %s csflags 0x%x -> 0x%x (restrict/LV cleared for DYLD insert)\n",
           exe, before, imgp->ip_csflags);
}
