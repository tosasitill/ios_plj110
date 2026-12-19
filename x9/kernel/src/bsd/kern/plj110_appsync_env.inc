/* Included after existing read-only BBFW equality helpers. Runtime files must
 * be separately staged with consent; absent/mismatched files never get injected.
 * Header contains only signed-runtime hashes, not per-application allowlists.
 */
struct plj110_appsync_file { const char *path; uint32_t size; uint8_t sha[32]; };
#include "../../../generated/plj110_appsync_runtime.inc"

/* On by default when the build carries a runtime manifest (the boot-args are at
 * their 607-byte limit); appsync=0 turns it off. Injection still requires the
 * exact runtime files on the root volume, so an unstaged device is unaffected. */
static int
plj110_appsync_enabled(void)
{
    return plj110_early_is() && plj110_arg("appsync", PLJ110_APPSYNC_RUNTIME_READY) == 1;
}

#if PLJ110_APPSYNC_RUNTIME_READY
/* Like plj110_bbfw_equal (size + SHA256, regular file, root:wheel) but the runtime
 * ships executables and dylibs as 0755, so only group/other write is refused
 * instead of demanding exactly 0644. */
static int
plj110_appsync_file_equal(const char *path, const uint8_t digest[32], uint32_t size)
{
    vnode_t vp = NULLVP;
    vfs_context_t ctx = vfs_context_kernel();
    int error = vnode_lookup(path, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
    if (error) return error;
    if (!vnode_isreg(vp)) { vnode_put(vp); return EEXIST; }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size); VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_uid); VATTR_WANTED(&va, va_gid);
    error = vnode_getattr(vp, &va, ctx);
    if (!error && (va.va_data_size != size || (va.va_mode & 07022) || va.va_uid || va.va_gid)) error = EPERM;
    /* Heap, not stack: PID1 -> vn_rdwr -> APFS -> container block I/O overflows 16 KiB (465). */
    SHA256_CTX hash; uint8_t sum[32]; const size_t chunk = 4096;
    uint8_t *buffer = error ? NULL : kalloc_data(chunk, Z_WAITOK);
    if (!error && !buffer) error = ENOMEM;
    SHA256_Init(&hash);
    for (uint32_t off = 0; !error && off < size;) {
        int n = (int)((size - off) < chunk ? size - off : chunk), resid = 0;
        error = vn_rdwr(UIO_READ, vp, (caddr_t)buffer, n, off, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, current_proc());
        if (!error && resid) error = EIO;
        if (!error) SHA256_Update(&hash, buffer, n);
        off += (uint32_t)n;
    }
    SHA256_Final(sum, &hash);
    if (buffer) kfree_data(buffer, chunk);
    if (!error && memcmp(sum, digest, 32)) error = EEXIST;
    vnode_put(vp);
    return error;
}

#endif

static int
plj110_appsync_exec_env(struct image_params *imgp, int ptr_size)
{
    (void)ptr_size; /* hashless/default build has no environment insertion */
    if (!plj110_appsync_enabled()) return 0;
    const char *executable = imgp->ip_strings + strlen(EXECUTABLE_KEY);
    if (strcmp(executable, "/usr/libexec/installd") &&
        strcmp(executable, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") &&
        strcmp(executable, "/System/Library/PrivateFrameworks/MobileInstallation.framework/XPCServices/"
                           "com.apple.MobileInstallationHelperService.xpc/com.apple.MobileInstallationHelperService")) return 0;
    const char *s = imgp->ip_endargv;
    for (int i = 0; i < imgp->ip_envc; ++i, s += strlen(s) + 1)
        if (!strncmp(s, "DYLD_INSERT_LIBRARIES=", 22)) {
            printf("PLJ110 APPSYNC: existing injection chain preserved; not appended\n");
            return 0;
        }
#if PLJ110_APPSYNC_RUNTIME_READY
    for (size_t i = 0; i < sizeof(plj110_appsync_files)/sizeof(plj110_appsync_files[0]); ++i) {
        const struct plj110_appsync_file *f = &plj110_appsync_files[i];
        int ferr = plj110_appsync_file_equal(f->path, f->sha, f->size);
        if (ferr) {
            printf("PLJ110 APPSYNC: runtime missing/changed (%s errno=%d); %s left unmodified\n", f->path, ferr, executable);
            return 0;
        }
    }
    static const char env[] = "DYLD_INSERT_LIBRARIES=" PLJ110_APPSYNC_LIBRARY;
    if (imgp->ip_argspace < sizeof(env) + (size_t)ptr_size) return E2BIG;
    int error = exec_add_user_string(imgp, CAST_USER_ADDR_T(env), UIO_SYSSPACE, TRUE);
    if (!error) {
        imgp->ip_argspace -= ptr_size;
        ++imgp->ip_envc;
        printf("PLJ110 APPSYNC: verified runtime environment appended to %s\n", executable);
    }
    return error;
#else
    printf("PLJ110 APPSYNC: no runtime manifest; %s left unmodified\n", executable);
    return 0;
#endif
}
