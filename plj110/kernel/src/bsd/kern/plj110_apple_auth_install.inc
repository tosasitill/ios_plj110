/* UniXNU PR381 Apple-auth staging: PID1 installs embedded suite bytes
 * (dylib/anisetted/plist) under /private/var/plj110/apple-auth; 0076
 * owner-compat inject points at the dylib there. Default on;
 * plj110_apple_auth=0 disables. When the build embedded the user's
 * Mac-minted APNs PKCS#12 (PLJ110_APPLE_AUTH_P12_PRESENT), it is staged
 * 0600 root at /private/var/db/unixnu-auth/apns_identity.p12, where
 * ios_auth_compat reads it; boot images carrying it are secret. */
#if __has_include("../../../generated/plj110_apple_auth.inc")
#pragma clang section rodata="__DATA,__plj110fw"
#include "../../../generated/plj110_apple_auth.inc"
#pragma clang section rodata=""
#endif
#ifndef PLJ110_APPLE_AUTH_READY
#define PLJ110_APPLE_AUTH_READY 0
#endif
#if __has_include("../../../generated/plj110_launchcache27.inc")
#pragma clang section rodata="__DATA,__plj110fw"
#include "../../../generated/plj110_launchcache27.inc"
#pragma clang section rodata=""
#endif
#ifndef PLJ110_LAUNCHCACHE27_READY
#define PLJ110_LAUNCHCACHE27_READY 0
#endif
#if PLJ110_LAUNCHCACHE27_READY
static int plj110_lc27_read(vnode_t vp, off_t off, void *buf, size_t len, vfs_context_t ctx)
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
static int plj110_launchcache27_install(proc_t p, user_addr_t scratch, user_addr_t end)
{
    static const char kCachePath[] = "/System/Library/xpc/launchd.plist";
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int e = vnode_lookup(kCachePath, 0, &vp, ctx);
    if (e) {
        printf("PLJ110 LAUNCHCACHE27: lookup %s errno=%d\n", kCachePath, e);
        return e;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    e = vnode_getattr(vp, &va, ctx);
    if (e || !VATTR_IS_SUPPORTED(&va, va_data_size)) {
        vnode_put(vp);
        printf("PLJ110 LAUNCHCACHE27: getattr errno=%d\n", e);
        return e ? e : EINVAL;
    }
    uint8_t trailer[32];
    if (va.va_data_size == PLJ110_LAUNCHCACHE27_NEW_SIZE) {
        e = plj110_lc27_read(vp, (off_t)(PLJ110_LAUNCHCACHE27_NEW_SIZE - 32u), trailer, 32u, ctx);
        vnode_put(vp);
        if (!e && !memcmp(trailer, plj110_lc27_new_trailer, 32u)) {
            printf("PLJ110 LAUNCHCACHE27: already applied (%u B)\n", PLJ110_LAUNCHCACHE27_NEW_SIZE);
            return 0;
        }
        printf("PLJ110 LAUNCHCACHE27: new-size trailer mismatch errno=%d; untouched\n", e);
        return 0;
    }
    off_t orig_table_off = (off_t)PLJ110_LAUNCHCACHE27_ORIG_TABLE;
    if (va.va_data_size == 2481697u) {
        /* Upgrade r2173 /Library/LaunchDaemons cache in-place: the original
         * object region [0..ORIG_TABLE) is untouched and its offset table
         * sits at 2139997. */
        orig_table_off = 2139997;
    } else if (va.va_data_size != PLJ110_LAUNCHCACHE27_ORIG_SIZE) {
        vnode_put(vp);
        printf("PLJ110 LAUNCHCACHE27: size %llu != %u; untouched\n",
               (unsigned long long)va.va_data_size, PLJ110_LAUNCHCACHE27_ORIG_SIZE);
        return 0;
    } else {
        e = plj110_lc27_read(vp, (off_t)(PLJ110_LAUNCHCACHE27_ORIG_SIZE - 32u), trailer, 32u, ctx);
        if (e || memcmp(trailer, plj110_lc27_orig_trailer, 32u)) {
            vnode_put(vp);
            printf("PLJ110 LAUNCHCACHE27: orig trailer mismatch errno=%d; untouched\n", e);
            return 0;
        }
    }
    uint8_t *buf = kalloc_data(PLJ110_LAUNCHCACHE27_NEW_SIZE, Z_WAITOK);
    if (!buf) {
        vnode_put(vp);
        printf("PLJ110 LAUNCHCACHE27: alloc %u failed\n", PLJ110_LAUNCHCACHE27_NEW_SIZE);
        return ENOMEM;
    }
    /* Read original objects region [0 .. ORIG_TABLE) */
    e = plj110_lc27_read(vp, 0, buf, PLJ110_LAUNCHCACHE27_ORIG_TABLE, ctx);
    /* Read original offset table right after appended objects */
    size_t objs_len = sizeof(plj110_lc27_appended_objs);
    size_t off_pos = PLJ110_LAUNCHCACHE27_ORIG_TABLE + objs_len;
    if (!e)
        e = plj110_lc27_read(vp, orig_table_off,
                         buf + off_pos, PLJ110_LAUNCHCACHE27_ORIG_TABLE_BYTES, ctx);
    vnode_put(vp);
    if (!e) {
        memcpy(buf + PLJ110_LAUNCHCACHE27_ORIG_TABLE, plj110_lc27_appended_objs, objs_len);
        memcpy(buf + off_pos + PLJ110_LAUNCHCACHE27_ORIG_TABLE_BYTES,
               plj110_lc27_appended_offs, sizeof(plj110_lc27_appended_offs));
        memcpy(buf + off_pos + PLJ110_LAUNCHCACHE27_ORIG_TABLE_BYTES + sizeof(plj110_lc27_appended_offs),
               plj110_lc27_new_trailer, sizeof(plj110_lc27_new_trailer));
        int created = 0;
        e = plj110_bbfw_write_own_mode(p, scratch, end, kCachePath, buf,
                                   PLJ110_LAUNCHCACHE27_NEW_SIZE, plj110_lc27_full_sha,
                                   0644, &created);
        if (!e) e = plj110_bbfw_equal_mode(kCachePath, plj110_lc27_full_sha,
                                       PLJ110_LAUNCHCACHE27_NEW_SIZE, 0644);
        printf("PLJ110 LAUNCHCACHE27: updated %u -> %u B created=%d errno=%d\n",
               PLJ110_LAUNCHCACHE27_ORIG_SIZE, PLJ110_LAUNCHCACHE27_NEW_SIZE, created, e);
    } else {
        printf("PLJ110 LAUNCHCACHE27: read failed errno=%d; untouched\n", e);
    }
    kfree_data(buf, PLJ110_LAUNCHCACHE27_NEW_SIZE);
    return e;
}
#endif
#if PLJ110_APPLE_AUTH_READY
static int plj110_apple_auth_install(proc_t p, user_addr_t scratch, user_addr_t end)
{
    if (!plj110_early_is() || plj110_arg("plj110_apple_auth", 1) == 0 ||
        proc_getpid(p) != 1) return 0;
    if (!plj110_ufs_root_active() || !plj110_ufs_root_writable()) return EROFS;
    static const char *dirs[] = {
        "/private/var/plj110/apple-auth/lib",
        "/private/var/plj110/apple-auth/libexec",
        "/private/var/plj110/apple-auth/daemons",
        "/private/var/db/unixnu-auth",
        "/private/var/mobile/Library/ApplePushService",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        int e = plj110_bbfw_directory(p, scratch, end, dirs[i]);
        if (e) return e;
    }
    struct { const char *path; const uint8_t *data; uint32_t bytes; const uint8_t *sha; mode_t mode; uid_t uid; } files[] = {
        { PLJ110_APPLE_AUTH_DYLIB_PATH, plj110_apple_auth_dylib_data,
          plj110_apple_auth_dylib_bytes, plj110_apple_auth_dylib_sha, 0644, 0 },
        { PLJ110_APPLE_AUTH_ANISETTED_PATH, plj110_apple_auth_anisetted_data,
          plj110_apple_auth_anisetted_bytes, plj110_apple_auth_anisetted_sha, 0755, 0 },
        { PLJ110_APPLE_AUTH_PLIST_PATH, plj110_apple_auth_plist_data,
          plj110_apple_auth_plist_bytes, plj110_apple_auth_plist_sha, 0644, 0 },
#if PLJ110_APPLE_AUTH_P12_PRESENT
        /* apsd runs as mobile (501): a 0600 root-owned p12 is unreadable
         * to it, so stage owner 501 at both loader paths. */
        { PLJ110_APPLE_AUTH_P12_PATH, plj110_apple_auth_p12_data,
          plj110_apple_auth_p12_bytes, plj110_apple_auth_p12_sha, 0600, 501 },
        { "/private/var/mobile/Library/ApplePushService/apns_identity.p12",
          plj110_apple_auth_p12_data, plj110_apple_auth_p12_bytes,
          plj110_apple_auth_p12_sha, 0600, 501 },
#endif
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        int created = 0;
        int e = plj110_bbfw_write_own_mode_uid(p, scratch, end, files[i].path, files[i].data,
                                  files[i].bytes, files[i].sha, files[i].mode,
                                  files[i].uid, files[i].uid, &created);
        if (!e) e = plj110_bbfw_equal_mode_uid(files[i].path, files[i].sha, files[i].bytes,
                                               files[i].mode, files[i].uid, files[i].uid);
        printf("PLJ110 APPLE AUTH: stage %s created=%d errno=%d\n",
               files[i].path, created, e);
        if (e) return e;
    }
    /* Best-effort LaunchDaemon registration via union-writable
     * /Library/LaunchDaemons; failure is logged, files stay staged. */
    int created = 0;
    int e = plj110_bbfw_directory(p, scratch, end, "/Library/LaunchDaemons");
    if (!e) e = plj110_bbfw_write_own(p, scratch, end,
        "/Library/LaunchDaemons/org.unixnu.anisetted.plist",
        plj110_apple_auth_plist_data, plj110_apple_auth_plist_bytes,
        plj110_apple_auth_plist_sha, &created);
    printf("PLJ110 APPLE AUTH: launchdaemon plist created=%d errno=%d\n", created, e);
#if PLJ110_LAUNCHCACHE27_READY
    int lc_err = plj110_launchcache27_install(p, scratch, end);
    if (lc_err) printf("PLJ110 LAUNCHCACHE27: install errno=%d (continuing boot)\n", lc_err);
#endif
    return 0;
}
#endif
