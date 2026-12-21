/* Own-code CommCenter call-domain adapter (plj110/baseband/cc_compat.c).
 * The MTK modem registers IMS and selects the voice domain itself; CommCenter
 * assumes Apple's AP IMS client and ends every dial on carriers whose bundle
 * sets Voice.BlockCallsOverCS (CBN 46015). The adapter answers only that
 * policy with false. No Apple binary, bundle, signature or preference is
 * edited here; plj110_bbfw_write refuses different files and symlinks.
 * Default on; plj110_cc_compat=0 disables install and injection. */
#include "../../../generated/plj110_cc_compat.inc"

/* CommCenter runs as _wireless, so the UI note's root/mobile rule does not
 * fit: accept notes only from a process named CommCenter. */
static int plj110_cc_note SYSCTL_HANDLER_ARGS
{
    #pragma unused(oidp,arg1,arg2)
    if (!req->newptr) return 0;
    char name[24];
    proc_selfname(name, sizeof(name));
    if (strcmp(name, "CommCenter")) return EPERM;
    char text[192];
    size_t n = req->newlen;
    if (n >= sizeof(text)) n = sizeof(text) - 1;
    int error = SYSCTL_IN(req, text, n);
    if (error) return error;
    text[n] = 0;
    for (size_t i = 0; i < n && text[i]; i++)
        if (text[i] < 32 || text[i] > 126) text[i] = '?';
    static uint32_t notes;
    if (__atomic_fetch_add(&notes, 1, __ATOMIC_RELAXED) >= 64) return 0;
    printf("PLJ110 CC USER: %s[%d] %s\n", name, proc_selfpid(), text);
    return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, plj110_cc_note,
    CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, plj110_cc_note, "A", "PLJ110 CommCenter adapter notes");

static bool plj110_cc_compat_installed;
static int plj110_cc_compat_install(proc_t p, user_addr_t scratch, user_addr_t end)
{
    if (!plj110_early_is() || plj110_arg("plj110_cc_compat", 1) != 1 || proc_getpid(p) != 1) return 0;
    if (!plj110_ufs_root_active() || !plj110_ufs_root_writable()) return EROFS;
    int e = plj110_bbfw_directory(p, scratch, end, "/private/var/plj110/telephony");
    if (e) return e;
    SHA256_CTX h; uint8_t hash[32]; SHA256_Init(&h);
    SHA256_Update(&h, plj110_cc_compat_data, sizeof(plj110_cc_compat_data)); SHA256_Final(hash, &h);
    if (memcmp(hash, plj110_cc_compat_sha, 32)) return EIO;
    int created = 0;
    e = plj110_bbfw_write(p, scratch, end, PLJ110_CC_COMPAT_PATH, plj110_cc_compat_data,
                     sizeof(plj110_cc_compat_data), plj110_cc_compat_sha, &created);
    if (!e) e = plj110_bbfw_equal(PLJ110_CC_COMPAT_PATH, plj110_cc_compat_sha, sizeof(plj110_cc_compat_data));
    if (!e) __atomic_store_n(&plj110_cc_compat_installed, true, __ATOMIC_RELEASE);
    printf("PLJ110 CC COMPAT: CommCenter call-domain adapter install created=%d errno=%d\n", created, e);
    return e;
}

static int plj110_cc_compat_exec_env(struct image_params *imgp, int ptr_size)
{
    if (!plj110_early_is() || plj110_arg("plj110_cc_compat", 1) != 1 ||
        !__atomic_load_n(&plj110_cc_compat_installed, __ATOMIC_ACQUIRE)) return 0;
    if (strcmp(imgp->ip_strings + strlen(EXECUTABLE_KEY),
               "/System/Library/Frameworks/CoreTelephony.framework/Support/CommCenter")) return 0;
    if (plj110_bbfw_equal(PLJ110_CC_COMPAT_PATH, plj110_cc_compat_sha, sizeof(plj110_cc_compat_data))) {
        printf("PLJ110 CC COMPAT: adapter changed/unreadable; CommCenter left unmodified\n");
        return 0;
    }
    int merged = plj110_ui_env_append_path(imgp->ip_endargv, &imgp->ip_strendp,
        &imgp->ip_envc, &imgp->ip_strspace, &imgp->ip_argspace,
        (size_t)ptr_size, "DYLD_INSERT_LIBRARIES=", PLJ110_CC_COMPAT_PATH);
    printf("PLJ110 CC COMPAT: CommCenter environment %s (rc=%d)\n",
        merged == 0 ? "merged" : merged == 1 ? "already carried the adapter" : "not changed", merged);
    return 0; /* never turn a valid exec into E2BIG */
}
