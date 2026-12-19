/* UniXNU PR381 Apple-auth staging: PID1 installs embedded suite bytes
 * (dylib/anisetted/plist) under /private/var/x9/apple-auth; 0076
 * owner-compat inject points at the dylib there. Default on;
 * x9_apple_auth=0 disables. When the build embedded the user's
 * Mac-minted APNs PKCS#12 (X9_APPLE_AUTH_P12_PRESENT), it is staged
 * 0600 root at /private/var/db/unixnu-auth/apns_identity.p12, where
 * ios_auth_compat reads it; boot images carrying it are secret. */
#if __has_include("../../../generated/x9_apple_auth.inc")
#pragma clang section rodata="__DATA,__x9fw"
#include "../../../generated/x9_apple_auth.inc"
#pragma clang section rodata=""
#endif
#ifndef X9_APPLE_AUTH_READY
#define X9_APPLE_AUTH_READY 0
#endif
#if __has_include("../../../generated/x9_launchcache27.inc")
#pragma clang section rodata="__DATA,__x9fw"
#include "../../../generated/x9_launchcache27.inc"
#pragma clang section rodata=""
#endif
#ifndef X9_LAUNCHCACHE27_READY
#define X9_LAUNCHCACHE27_READY 0
#endif
#if X9_LAUNCHCACHE27_READY
static int x9_lc27_read(vnode_t vp, off_t off, void *buf, size_t len, vfs_context_t ctx)
{
    uio_t auio = uio_create(1, off, UIO_SYSSPACE, UIO_READ);
    if (auio == NULL) return ENOMEM;
    int e = uio_addiov(auio, CAST_USER_ADDR_T((char *)buf), len);
    if (!e) {
        e = VNOP_READ(vp, auio, 0, ctx);
        if (!e && uio_resid(auio) != 0) e = EIO;
    }
    uio_free(auio);
    return e;
}

/* Append-only update to 24A446 /System/Library/xpc/launchd.plist so launchd
 * spawns org.unixnu.anisetted and org.unixnu.corefp-helper (launchd ignores
 * /Library/LaunchDaemons when booting with launchd_unsecure_cache=1). Only
 * the ~6.8 KiB delta is embedded; every original object/offset stays intact. */
static int x9_launchcache27_install(proc_t p, user_addr_t scratch, user_addr_t end)
{
    static const char kCachePath[] = "/System/Library/xpc/launchd.plist";
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int e = vnode_lookup(kCachePath, 0, &vp, ctx);
    if (e) {
        printf("X9 LAUNCHCACHE27: lookup %s errno=%d\n", kCachePath, e);
        return e;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    e = vnode_getattr(vp, &va, ctx);
    if (e || !VATTR_IS_SUPPORTED(&va, va_data_size)) {
        vnode_put(vp);
        printf("X9 LAUNCHCACHE27: getattr errno=%d\n", e);
        return e ? e : EINVAL;
    }
    uint8_t trailer[32];
    if (va.va_data_size == X9_LAUNCHCACHE27_NEW_SIZE) {
        e = x9_lc27_read(vp, (off_t)(X9_LAUNCHCACHE27_NEW_SIZE - 32u), trailer, 32u, ctx);
        vnode_put(vp);
        if (!e && !memcmp(trailer, x9_lc27_new_trailer, 32u)) {
            printf("X9 LAUNCHCACHE27: already applied (%u B)\n", X9_LAUNCHCACHE27_NEW_SIZE);
            return 0;
        }
        printf("X9 LAUNCHCACHE27: new-size trailer mismatch errno=%d; untouched\n", e);
        return 0;
    }
    off_t orig_table_off = (off_t)X9_LAUNCHCACHE27_ORIG_TABLE;
    if (va.va_data_size == 2481697u) {
        /* Upgrade r2173 /Library/LaunchDaemons cache in-place: the original
         * object region [0..ORIG_TABLE) is untouched and its offset table
         * sits at 2139997. */
        orig_table_off = 2139997;
    } else if (va.va_data_size != X9_LAUNCHCACHE27_ORIG_SIZE) {
        vnode_put(vp);
        printf("X9 LAUNCHCACHE27: size %llu != %u; untouched\n",
               (unsigned long long)va.va_data_size, X9_LAUNCHCACHE27_ORIG_SIZE);
        return 0;
    } else {
        e = x9_lc27_read(vp, (off_t)(X9_LAUNCHCACHE27_ORIG_SIZE - 32u), trailer, 32u, ctx);
        if (e || memcmp(trailer, x9_lc27_orig_trailer, 32u)) {
            vnode_put(vp);
            printf("X9 LAUNCHCACHE27: orig trailer mismatch errno=%d; untouched\n", e);
            return 0;
        }
    }
    uint8_t *buf = kalloc_data(X9_LAUNCHCACHE27_NEW_SIZE, Z_WAITOK);
    if (!buf) {
        vnode_put(vp);
        printf("X9 LAUNCHCACHE27: alloc %u failed\n", X9_LAUNCHCACHE27_NEW_SIZE);
        return ENOMEM;
    }
    /* Read original objects region [0 .. ORIG_TABLE) */
    e = x9_lc27_read(vp, 0, buf, X9_LAUNCHCACHE27_ORIG_TABLE, ctx);
    /* Read original offset table right after appended objects */
    size_t objs_len = sizeof(x9_lc27_appended_objs);
    size_t off_pos = X9_LAUNCHCACHE27_ORIG_TABLE + objs_len;
    if (!e)
        e = x9_lc27_read(vp, orig_table_off,
                         buf + off_pos, X9_LAUNCHCACHE27_ORIG_TABLE_BYTES, ctx);
    vnode_put(vp);
    if (!e) {
        memcpy(buf + X9_LAUNCHCACHE27_ORIG_TABLE, x9_lc27_appended_objs, objs_len);
        memcpy(buf + off_pos + X9_LAUNCHCACHE27_ORIG_TABLE_BYTES,
               x9_lc27_appended_offs, sizeof(x9_lc27_appended_offs));
        memcpy(buf + off_pos + X9_LAUNCHCACHE27_ORIG_TABLE_BYTES + sizeof(x9_lc27_appended_offs),
               x9_lc27_new_trailer, sizeof(x9_lc27_new_trailer));
        int created = 0;
        e = x9_bbfw_write_own_mode(p, scratch, end, kCachePath, buf,
                                   X9_LAUNCHCACHE27_NEW_SIZE, x9_lc27_full_sha,
                                   0644, &created);
        if (!e) e = x9_bbfw_equal_mode(kCachePath, x9_lc27_full_sha,
                                       X9_LAUNCHCACHE27_NEW_SIZE, 0644);
        printf("X9 LAUNCHCACHE27: updated %u -> %u B created=%d errno=%d\n",
               X9_LAUNCHCACHE27_ORIG_SIZE, X9_LAUNCHCACHE27_NEW_SIZE, created, e);
    } else {
        printf("X9 LAUNCHCACHE27: read failed errno=%d; untouched\n", e);
    }
    kfree_data(buf, X9_LAUNCHCACHE27_NEW_SIZE);
    return e;
}
#endif
#if X9_APPLE_AUTH_READY
static int x9_apple_auth_install(proc_t p, user_addr_t scratch, user_addr_t end)
{
    if (!sweet_early_is_x9() || sweet_x9_arg("x9_apple_auth", 1) == 0 ||
        proc_getpid(p) != 1) return 0;
    if (!sweet_x9_ufs_root_active() || !sweet_x9_ufs_root_writable()) return EROFS;
    static const char *dirs[] = {
        "/private/var/x9/apple-auth/lib",
        "/private/var/x9/apple-auth/libexec",
        "/private/var/x9/apple-auth/daemons",
        "/private/var/db/unixnu-auth",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        int e = x9_bbfw_directory(p, scratch, end, dirs[i]);
        if (e) return e;
    }
    struct { const char *path; const uint8_t *data; uint32_t bytes; const uint8_t *sha; mode_t mode; } files[] = {
        { X9_APPLE_AUTH_DYLIB_PATH, x9_apple_auth_dylib_data,
          x9_apple_auth_dylib_bytes, x9_apple_auth_dylib_sha, 0644 },
        { X9_APPLE_AUTH_ANISETTED_PATH, x9_apple_auth_anisetted_data,
          x9_apple_auth_anisetted_bytes, x9_apple_auth_anisetted_sha, 0755 },
        { X9_APPLE_AUTH_PLIST_PATH, x9_apple_auth_plist_data,
          x9_apple_auth_plist_bytes, x9_apple_auth_plist_sha, 0644 },
#if X9_APPLE_AUTH_P12_PRESENT
        { X9_APPLE_AUTH_P12_PATH, x9_apple_auth_p12_data,
          x9_apple_auth_p12_bytes, x9_apple_auth_p12_sha, 0600 },
#endif
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        int created = 0;
        int e = x9_bbfw_write_own_mode(p, scratch, end, files[i].path, files[i].data,
                                  files[i].bytes, files[i].sha, files[i].mode, &created);
        if (!e) e = x9_bbfw_equal_mode(files[i].path, files[i].sha, files[i].bytes, files[i].mode);
        printf("X9 APPLE AUTH: stage %s created=%d errno=%d\n",
               files[i].path, created, e);
        if (e) return e;
    }
    /* Best-effort LaunchDaemon registration via union-writable
     * /Library/LaunchDaemons; failure is logged, files stay staged. */
    int created = 0;
    int e = x9_bbfw_directory(p, scratch, end, "/Library/LaunchDaemons");
    if (!e) e = x9_bbfw_write_own(p, scratch, end,
        "/Library/LaunchDaemons/org.unixnu.anisetted.plist",
        x9_apple_auth_plist_data, x9_apple_auth_plist_bytes,
        x9_apple_auth_plist_sha, &created);
    printf("X9 APPLE AUTH: launchdaemon plist created=%d errno=%d\n", created, e);
#if X9_LAUNCHCACHE27_READY
    int lc_err = x9_launchcache27_install(p, scratch, end);
    if (lc_err) printf("X9 LAUNCHCACHE27: install errno=%d (continuing boot)\n", lc_err);
#endif
    return 0;
}
#endif
