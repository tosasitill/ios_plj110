/* Built into kern_exec after the existing non-destructive BBFW file helpers.
 * Publish only our hash-addressed dylib; never overwrite an Apple file, plist,
 * existing different file or symlink. No mailbox/partition layout changes.
 */
#include "../../../generated/plj110_torch_bridge.inc"
/* Defined by plj110_camera_install.inc below in this translation unit. The camera
 * has its own mode/install/hash gate; an unavailable camera never blocks torch.
 * Compose before publishing the key, rather than adding a second DYLD key. */
static const char *plj110_camera_exec_library(void);
static bool plj110_torch_bridge_installed;
static int plj110_torch_install(proc_t p, user_addr_t scratch, user_addr_t end)
{
    if (!plj110_early_is() || plj110_arg("plj110_torch", 0) != 3 || proc_getpid(p) != 1) return 0;
    if (!plj110_ufs_root_active() || !plj110_ufs_root_writable()) return EROFS;
    int e = plj110_bbfw_directory(p, scratch, end, "/private/var/plj110/torch"); if (e) return e;
    SHA256_CTX h; uint8_t hash[32]; SHA256_Init(&h);
    SHA256_Update(&h, plj110_torch_bridge_data, sizeof(plj110_torch_bridge_data)); SHA256_Final(hash, &h);
    if (memcmp(hash, plj110_torch_bridge_sha, 32)) return EIO;
    int created = 0;
    e = plj110_bbfw_write(p, scratch, end, PLJ110_TORCH_BRIDGE_PATH, plj110_torch_bridge_data,
                      sizeof(plj110_torch_bridge_data), plj110_torch_bridge_sha, &created);
    if (!e) e = plj110_bbfw_equal(PLJ110_TORCH_BRIDGE_PATH, plj110_torch_bridge_sha, sizeof(plj110_torch_bridge_data));
    if (!e) __atomic_store_n(&plj110_torch_bridge_installed, true, __ATOMIC_RELEASE);
    printf("PLJ110 TORCH: bridge install created=%d errno=%d (own-code only)\n", created, e);
    return e;
}
static int plj110_torch_exec_env(struct image_params *imgp, int ptr_size)
{
    if (!plj110_early_is() || plj110_arg("plj110_torch", 0) != 3 ||
        !__atomic_load_n(&plj110_torch_bridge_installed, __ATOMIC_ACQUIRE) ||
        strcmp(imgp->ip_strings + strlen(EXECUTABLE_KEY), "/usr/sbin/mediaserverd")) return 0;
    /* An explicitly supplied injection chain belongs to its caller. Do not
     * append a duplicate DYLD key (dyld's first/last-key behavior can differ). */
    const char *s = imgp->ip_endargv;
    for (int i = 0; i < imgp->ip_envc; i++, s += strlen(s) + 1)
        if (!strncmp(s, "DYLD_INSERT_LIBRARIES=", 22)) return 0;
    if (plj110_bbfw_equal(PLJ110_TORCH_BRIDGE_PATH, plj110_torch_bridge_sha, sizeof(plj110_torch_bridge_data))) {
        printf("PLJ110 TORCH: bridge changed/unreadable; mediaserverd left unmodified\n"); return 0;
    }
    static const char torch_env[] = "DYLD_INSERT_LIBRARIES=" PLJ110_TORCH_BRIDGE_PATH;
    const char *camera = plj110_camera_exec_library();
    char combined[sizeof(torch_env) + MAXPATHLEN];
    const char *env = torch_env;
    size_t bytes = sizeof(torch_env);
    if (camera) {
        int n = snprintf(combined, sizeof(combined), "%s:%s", torch_env, camera);
        if (n < 0 || (size_t)n >= sizeof(combined)) return E2BIG;
        env = combined; bytes = (size_t)n + 1;
    }
    if (imgp->ip_argspace < bytes + (size_t)ptr_size) return E2BIG;
    int e = exec_add_user_string(imgp, CAST_USER_ADDR_T(env), UIO_SYSSPACE, TRUE);
    if (!e) { imgp->ip_argspace -= ptr_size; imgp->ip_envc++;
        printf("PLJ110 TORCH: mediaserverd bridge environment appended%s\n",
            camera ? " (camera included in the same DYLD key)" : ""); }
    return e;
}
