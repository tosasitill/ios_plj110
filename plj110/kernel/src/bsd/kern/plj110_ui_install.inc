/* Own-code installer only, PLJ110 board default on; plj110_ui=0 disables. No Apple binary or
 * preference rewrite here. plj110_bbfw_write refuses different files and symlinks.
 */
#include "../../../generated/plj110_ui_bridge.inc"
#include "plj110_ui_env.h"
/* The bridge's os_log output is not present on the USB serial console.
 * Keep its constructor, UUID and hook decisions visible without granting
 * access to any UI state. */
static int plj110_ui_note SYSCTL_HANDLER_ARGS
{
    #pragma unused(oidp,arg1,arg2)
    if (!req->newptr) return 0;
    uid_t uid = kauth_getuid();
    if (uid != 0 && uid != 501) return EPERM;
    char text[192];
    size_t n = req->newlen;
    if (n >= sizeof(text)) n = sizeof(text) - 1;
    int error = SYSCTL_IN(req, text, n);
    if (error) return error;
    text[n] = 0;
    for (size_t i = 0; i < n && text[i]; i++)
        if (text[i] < 32 || text[i] > 126) text[i] = '?';
    static uint32_t notes;
    if (__atomic_fetch_add(&notes, 1, __ATOMIC_RELAXED) >= 256) return 0;
    char name[24];
    proc_selfname(name, sizeof(name));
    printf("PLJ110 UI USER: %s[%d] %s\n", name, proc_selfpid(), text);
    return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, plj110_ui_note,
    CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, plj110_ui_note, "A", "PLJ110 UI bridge notes (root/mobile)");
static bool plj110_ui_bridge_installed;
static int plj110_ui_install(proc_t p, user_addr_t scratch, user_addr_t end)
{
    if (!plj110_early_is() || plj110_arg("plj110_ui", 0) != 1 || proc_getpid(p) != 1) return 0;
    if (!plj110_ufs_root_active() || !plj110_ufs_root_writable()) return EROFS;
    int e = plj110_bbfw_directory(p, scratch, end, "/private/var/plj110/display");
    if (e) return e;
    SHA256_CTX h; uint8_t hash[32]; SHA256_Init(&h);
    SHA256_Update(&h, plj110_ui_bridge_data, sizeof(plj110_ui_bridge_data)); SHA256_Final(hash, &h);
    if (memcmp(hash, plj110_ui_bridge_sha, 32)) return EIO;
    int created = 0;
    e = plj110_bbfw_write(p, scratch, end, PLJ110_UI_BRIDGE_PATH, plj110_ui_bridge_data,
                     sizeof(plj110_ui_bridge_data), plj110_ui_bridge_sha, &created);
    if (!e) e = plj110_bbfw_equal(PLJ110_UI_BRIDGE_PATH, plj110_ui_bridge_sha, sizeof(plj110_ui_bridge_data));
    if (!e) __atomic_store_n(&plj110_ui_bridge_installed, true, __ATOMIC_RELEASE);
    printf("PLJ110 UI: own UI bridge install created=%d errno=%d\n", created, e);
    return e;
}
static int plj110_ui_exec_env(struct image_params *imgp, int ptr_size)
{
    if (!plj110_early_is() || plj110_arg("plj110_ui", 0) != 1 ||
        !__atomic_load_n(&plj110_ui_bridge_installed, __ATOMIC_ACQUIRE)) return 0;
    const char *exe = imgp->ip_strings + strlen(EXECUTABLE_KEY);
    /* The D93 bridge also supplies display layout to UIKit applications.
     * Its legacy keypad adjustment remains exclusive to MobilePhone. */
    const bool springboard = !strcmp(exe,
        "/System/Library/CoreServices/SpringBoard.app/SpringBoard");
    const bool mobile_phone = plj110_arg("plj110_fill", 0) == 1 &&
        !strcmp(exe, "/Applications/MobilePhone.app/MobilePhone");
    const bool uikit_app = !strnstr(exe, ".appex/", 256) && !strnstr(exe, ".xpc/", 256) &&
        (!strncmp(exe, "/Applications/", 14) ||
         !strncmp(exe, "/System/Applications/", 21) ||
         !strncmp(exe, "/var/containers/Bundle/Application/", 35) ||
         !strncmp(exe, "/private/var/containers/Bundle/Application/", 43));
    if (!springboard && !mobile_phone && !uikit_app) return 0;
    if (plj110_bbfw_equal(PLJ110_UI_BRIDGE_PATH, plj110_ui_bridge_sha, sizeof(plj110_ui_bridge_data))) {
        printf("PLJ110 UI: bridge changed/unreadable; target left unmodified\n");
        return 0;
    }
    /* Merge with the existing chain instead of skipping it. AppSync and other
     * own-code bridges may already have added DYLD_INSERT_LIBRARIES; dropping
     * ours here is why 548 had no statusbar hook at all. */
    int merged = plj110_ui_env_append_path(imgp->ip_endargv, &imgp->ip_strendp,
        &imgp->ip_envc, &imgp->ip_strspace, &imgp->ip_argspace,
        (size_t)ptr_size, "DYLD_INSERT_LIBRARIES=", PLJ110_UI_BRIDGE_PATH);
    if (merged == 0)
        printf("PLJ110 UI: verified %s UI environment merged\n",
            springboard ? "SpringBoard" : mobile_phone ? "MobilePhone" : "UIKit app");
    else if (merged == 1)
        printf("PLJ110 UI: UI bridge already present in injection chain\n");
    else
        printf("PLJ110 UI: injection chain malformed or full; target left unmodified\n");
    /* A diagnostic bridge must never turn an otherwise valid exec into E2BIG. */
    return 0;
}
