/* Own-code installer only, X9 board default on; x9_ui=0 disables. No Apple binary or
 * preference rewrite here. x9_bbfw_write refuses different files and symlinks.
 */
#include "../../../generated/x9_ui_bridge.inc"
#include "x9_ui_env.h"
static bool x9_ui_bridge_installed;
static int x9_ui_install(proc_t p, user_addr_t scratch, user_addr_t end)
{
    if (!sweet_early_is_x9() || sweet_x9_arg("x9_ui", 0) != 1 || proc_getpid(p) != 1) return 0;
    if (!sweet_x9_ufs_root_active() || !sweet_x9_ufs_root_writable()) return EROFS;
    int e = x9_bbfw_directory(p, scratch, end, "/private/var/x9/display");
    if (e) return e;
    SHA256_CTX h; uint8_t hash[32]; SHA256_Init(&h);
    SHA256_Update(&h, x9_ui_bridge_data, sizeof(x9_ui_bridge_data)); SHA256_Final(hash, &h);
    if (memcmp(hash, x9_ui_bridge_sha, 32)) return EIO;
    int created = 0;
    e = x9_bbfw_write(p, scratch, end, X9_UI_BRIDGE_PATH, x9_ui_bridge_data,
                     sizeof(x9_ui_bridge_data), x9_ui_bridge_sha, &created);
    if (!e) e = x9_bbfw_equal(X9_UI_BRIDGE_PATH, x9_ui_bridge_sha, sizeof(x9_ui_bridge_data));
    if (!e) __atomic_store_n(&x9_ui_bridge_installed, true, __ATOMIC_RELEASE);
    printf("X9 UI: own statusbar bridge install created=%d errno=%d\n", created, e);
    return e;
}
static int x9_ui_exec_env(struct image_params *imgp, int ptr_size)
{
    if (!sweet_early_is_x9() || sweet_x9_arg("x9_ui", 0) != 1 ||
        !__atomic_load_n(&x9_ui_bridge_installed, __ATOMIC_ACQUIRE)) return 0;
    const char *exe = imgp->ip_strings + strlen(EXECUTABLE_KEY);
    /* First narrow runtime proof: SpringBoard only. App-wide injection is
     * deliberately deferred until root layout/clipping/gestures are verified.
     */
    if (strcmp(exe, "/System/Library/CoreServices/SpringBoard.app/SpringBoard")) return 0;
    if (x9_bbfw_equal(X9_UI_BRIDGE_PATH, x9_ui_bridge_sha, sizeof(x9_ui_bridge_data))) {
        printf("X9 UI: bridge changed/unreadable; SpringBoard left unmodified\n");
        return 0;
    }
    /* Merge with the existing chain instead of skipping it. AppSync and other
     * own-code bridges may already have added DYLD_INSERT_LIBRARIES; dropping
     * ours here is why 548 had no statusbar hook at all. */
    int merged = x9_ui_env_append_path(imgp->ip_endargv, &imgp->ip_strendp,
        &imgp->ip_envc, &imgp->ip_strspace, &imgp->ip_argspace,
        (size_t)ptr_size, "DYLD_INSERT_LIBRARIES=", X9_UI_BRIDGE_PATH);
    if (merged == 0)
        printf("X9 UI: verified SpringBoard statusbar environment merged\n");
    else if (merged == 1)
        printf("X9 UI: statusbar bridge already present in injection chain\n");
    else
        printf("X9 UI: injection chain malformed or full; SpringBoard left unmodified\n");
    /* A diagnostic bridge must never turn an otherwise valid exec into E2BIG. */
    return 0;
}
