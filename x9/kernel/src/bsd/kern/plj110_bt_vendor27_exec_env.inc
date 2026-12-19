/* 24A446 type-zero vendor bridge (PLJ110Vendor27): own-code dylib, PID1
 * installs embedded bytes, exec hook injects into stock bluetoothd only
 * after size+SHA256 verification (AppSync pattern). Default on;
 * plj110_bt_vendor=0 or env PLJ110_BT_VENDOR=0 disables. No Apple file rewritten,
 * no vendor success faked: chip enum forced to THIRD_PARTY_DONGLE so the
 * stock stack skips Broadcom VSCs the MT6653 must reject. */
#if __has_include("../../../generated/plj110_bt_vendor27.inc")
#pragma clang section rodata="__DATA,__plj110fw"
#include "../../../generated/plj110_bt_vendor27.inc"
#pragma clang section rodata=""
#endif
#ifndef PLJ110_BT_VENDOR27_READY
#define PLJ110_BT_VENDOR27_READY 0
#endif
#if PLJ110_BT_VENDOR27_READY
static bool plj110_bt_vendor27_installed;
static int plj110_bt_vendor27_enabled(void)
{
    return plj110_early_is() && plj110_arg("plj110_bt_vendor", 1) != 0;
}
static int plj110_bt_vendor27_install(proc_t p, user_addr_t scratch, user_addr_t end)
{
    if (!plj110_bt_vendor27_enabled() || proc_getpid(p) != 1) return 0;
    if (!plj110_ufs_root_active() || !plj110_ufs_root_writable()) return EROFS;
    int e = plj110_bbfw_directory(p, scratch, end, "/private/var/plj110/bluetooth/24A446/lib");
    if (e) return e;
    int created = 0;
    e = plj110_bbfw_write_own(p, scratch, end, PLJ110_BT_VENDOR27_LIBRARY,
                      plj110_bt_vendor27_data, plj110_bt_vendor27_bytes,
                      plj110_bt_vendor27_sha, &created);
    if (!e) e = plj110_bbfw_equal(PLJ110_BT_VENDOR27_LIBRARY, plj110_bt_vendor27_sha,
                              plj110_bt_vendor27_bytes);
    if (!e) __atomic_store_n(&plj110_bt_vendor27_installed, true, __ATOMIC_RELEASE);
    printf("PLJ110 BT VENDOR27: bridge install created=%d errno=%d\n", created, e);
    return e;
}
static int plj110_bt_vendor27_exec_env(struct image_params *imgp, int ptr_size)
{
    if (!plj110_bt_vendor27_enabled() ||
        !__atomic_load_n(&plj110_bt_vendor27_installed, __ATOMIC_ACQUIRE)) return 0;
    if (strcmp(imgp->ip_strings + strlen(EXECUTABLE_KEY), "/usr/sbin/bluetoothd"))
        return 0;
    const char *s = imgp->ip_endargv;
    for (int i = 0; i < imgp->ip_envc; i++, s += strlen(s) + 1)
        if (!strncmp(s, "DYLD_INSERT_LIBRARIES=", 22) ||
            !strncmp(s, "PLJ110_BT_VENDOR=", 16)) {
            printf("PLJ110 BT VENDOR27: existing environment kept; bridge skipped\n");
            return 0;
        }
    if (plj110_bbfw_equal(PLJ110_BT_VENDOR27_LIBRARY, plj110_bt_vendor27_sha,
                      plj110_bt_vendor27_bytes)) {
        printf("PLJ110 BT VENDOR27: installed bridge rejected; bluetoothd unmodified\n");
        return 0;
    }
    static const char env[] = "DYLD_INSERT_LIBRARIES=" PLJ110_BT_VENDOR27_LIBRARY;
    if (imgp->ip_argspace < sizeof(env) + (size_t)ptr_size) return E2BIG;
    int e = exec_add_user_string(imgp, CAST_USER_ADDR_T(env), UIO_SYSSPACE, TRUE);
    if (!e) {
        imgp->ip_argspace -= ptr_size;
        imgp->ip_envc++;
        printf("PLJ110 BT VENDOR27: hash-verified type0 bridge appended to bluetoothd\n");
    }
    return e;
}
#else
static int plj110_bt_vendor27_install(proc_t p, user_addr_t s, user_addr_t e)
{ (void)p; (void)s; (void)e; return 0; }
static int plj110_bt_vendor27_exec_env(struct image_params *i, int n)
{ (void)i; (void)n; return 0; }
#endif
