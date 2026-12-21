/*
 * ios_auth_compat.m -- UniXNU standalone iOS/iPadOS Apple ID, iCloud & APNs
 * compatibility dylib (/usr/lib/libunixnu_ios_auth_compat.dylib).
 *
 * Adapted modularly from nx789j-hakios-ios26 (userland/inject_store26.m) for
 * stock non-jailbroken UniXNU iOS/iPadOS kernels (zero Substrate dependency):
 *   1. Non-SEP Keychain protection-class mapping (akpu / SecAccessControl -> cku)
 *      via Darwin DYLD_INTERPOSE on SecItemAdd / SecItemUpdate.
 *   2. Default-on loopback Anisette-v3 relay (unixnu-anisetted on 127.0.0.1:6969),
 *      GSA 4-tuple alignment (gsa.apple.com / gsas.apple.com / idmsa.apple.com),
 *      AIASSession Request.cpd alignment, and BAA VM/process exemption.
 *   3. Strict HTTPS *.icloud.com header alignment, AppleAccount Absinthe skip,
 *      and AADeviceProvisioningSession relay.
 *   4. cdpd non-SEP interactive CDP/Octagon UI prompt short-circuit (strictly cdpd).
 *   5. cloudd Personal Persona normalization, *.icloud.com C2 header alignment,
 *      and *.icloud-content.com HTTP/3 guard (strictly cloudd).
 *   6. apsd default-on BAA opt-out & standalone PKCS#12 client identity loader
 *      (PART 4F, strictly apsd) + akd APNs fast-nil / cmd=100 guard / token file.
 *
 * Enabled by default with zero pre-created files. Create
 * /private/var/db/unixnu-auth/disable_auth_compat to opt out completely, or
 * place a custom loopback URL (or "off") in /private/var/db/unixnu-auth/anisette_url.txt.
 */

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <dispatch/dispatch.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "anisetted/unixnu_anisette_util.h"

#define UNIXNU_AUTH_STATE_DIR            "/private/var/db/unixnu-auth"
#define UNIXNU_AUTH_DISABLE_PATH         "/private/var/db/unixnu-auth/disable_auth_compat"
#define UNIXNU_AUTH_ANISETTE_URL_PATH    "/private/var/db/unixnu-auth/anisette_url.txt"
#define UNIXNU_AUTH_DEFAULT_ANISETTE_URL "http://127.0.0.1:6969"
#define UNIXNU_AUTH_CDPD_GUARD_PATH      "/private/var/db/unixnu-auth/cdpd_guard.txt"
#define UNIXNU_AUTH_APNS_TOKEN_PATH      "/private/var/db/unixnu-auth/apns_token.txt"
#define UNIXNU_AUTH_APNS_P12_PRIMARY     "/private/var/db/unixnu-auth/apns_identity.p12"
#define UNIXNU_AUTH_APNS_P12_FALLBACK    "/private/var/mobile/Library/ApplePushService/apns_identity.p12"
#define UNIXNU_AUTH_APNS_PASS_PRIMARY    "/private/var/db/unixnu-auth/apns_identity.pass"
#define UNIXNU_AUTH_APNS_PASS_FALLBACK   "/private/var/mobile/Library/ApplePushService/apns_identity.pass"
#define UNIXNU_AUTH_APNS_P12_MIN_BYTES   256u
#define UNIXNU_AUTH_APNS_P12_MAX_BYTES   (64u * 1024u)
#define UNIXNU_AUTH_APNS_PASS_MAX_BYTES  256u
#define UNIXNU_AUTH_APNS_TOKEN_MIN_HEX   64u
#define UNIXNU_AUTH_APNS_TOKEN_MAX_HEX   128u
#define UNIXNU_AUTH_RETRY_TTL_MS         5000LL
#define UNIXNU_AUTH_ANISETTE_TTL_MS      2000LL
#define UNIXNU_LEGACY_SYNTH_PERSONA      "11111111-1111-4111-8111-000000000501"
#define UNIXNU_PERSONAL_PERSONA_FALLBACK "FEEDEEEE-DDDD-CCCC-BBBB-0000000001F5"

#define DYLD_INTERPOSE(_replacement, _replacee)                                           \
    __attribute__((used)) static struct {                                                 \
        const void *replacement;                                                          \
        const void *replacee;                                                             \
    } _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = {           \
        (const void *)(uintptr_t)&_replacement,                                           \
        (const void *)(uintptr_t)&_replacee,                                              \
    }

static char g_proc[64] = "";
static bool g_disabled = false;
static bool g_is_akd = false;
static bool g_is_apsd = false;
static bool g_is_cdpd = false;
static bool g_is_cloudd = false;
static bool g_is_rapportd = false;
static bool g_is_icloud_auth_client = false;
static bool g_needs_kc_compat = false;
static bool g_verbose = false;
static bool g_is_preferences = false;
static int64_t g_boot_logged_ms = 0LL;

static int64_t
unixnu_monotonic_ms(void);

static void
unixnu_boot_log(const char *fmt, ...)
{
    int64_t now = unixnu_monotonic_ms();
    int64_t last = __atomic_load_n(&g_boot_logged_ms, __ATOMIC_ACQUIRE);
    if (now - last < 30000LL) {
        return;
    }
    if (!__atomic_compare_exchange_n(&g_boot_logged_ms, &last, now,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static int64_t
unixnu_monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0LL;
    }
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void
unixnu_log(const char *fmt, ...)
{
    if (!g_verbose) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static int
unixnu_open_retry(const char *path, int flags)
{
    int fd;
    do {
        fd = open(path, flags, 0);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

static bool
unixnu_check_disable_sentinel(void)
{
    struct stat st;
    return lstat(UNIXNU_AUTH_DISABLE_PATH, &st) == 0;
}

static bool
unixnu_swizzle_method(const char *cls_name, const char *sel_name, bool is_class_method,
                      IMP replacement, IMP *orig_out)
{
    Class cls = objc_getClass(cls_name);
    if (cls == Nil) {
        return false;
    }
    SEL sel = sel_registerName(sel_name);
    Method m = is_class_method ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
    if (m == NULL) {
        return false;
    }
    IMP cur = method_getImplementation(m);
    if (cur == replacement) {
        return true;
    }
    IMP prev = method_setImplementation(m, replacement);
    if (orig_out != NULL) {
        __atomic_store_n(orig_out, prev, __ATOMIC_RELEASE);
    }
    return prev != NULL;
}

static void
unixnu_dict_set_ci(NSMutableDictionary *dict, NSString *key, id value)
{
    if (dict == nil || key == nil || value == nil) {
        return;
    }
    NSMutableArray *toRemove = nil;
    for (id existing in dict) {
        if ([existing isKindOfClass:[NSString class]] &&
            [(NSString *)existing caseInsensitiveCompare:key] == NSOrderedSame &&
            ![(NSString *)existing isEqualToString:key]) {
            if (toRemove == nil) {
                toRemove = [NSMutableArray arrayWithCapacity:2];
            }
            [toRemove addObject:existing];
        }
    }
    if (toRemove != nil) {
        [dict removeObjectsForKeys:toRemove];
    }
    dict[key] = value;
}

/* ============================================================================
 * Module 1: Non-SEP Keychain Protection-Class Mapping (akpu/SecAccessControl -> cku)
 * ============================================================================ */

static _Thread_local int t_in_sec_item = 0;

static CFDictionaryRef
unixnu_adjust_kc_dict(CFDictionaryRef dict)
{
    if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID()) {
        return NULL;
    }
    CFTypeRef ac = CFDictionaryGetValue(dict, kSecAttrAccessControl);
    CFTypeRef acc = CFDictionaryGetValue(dict, kSecAttrAccessible);
    if (ac != NULL) {
        CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
        if (copy != NULL) {
            CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
            CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
        }
        return copy;
    }
    if (acc != NULL && CFGetTypeID(acc) == CFStringGetTypeID() &&
        CFEqual(acc, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly)) {
        CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
        if (copy != NULL) {
            CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
        }
        return copy;
    }
    return NULL;
}

static OSStatus
unixnu_SecItemAdd(CFDictionaryRef attributes, CFTypeRef *result)
{
    if (g_disabled || !g_needs_kc_compat || t_in_sec_item > 0) {
        return SecItemAdd(attributes, result);
    }
    t_in_sec_item++;
    CFDictionaryRef adj = unixnu_adjust_kc_dict(attributes);
    OSStatus st = SecItemAdd(adj != NULL ? adj : attributes, result);
    if (adj != NULL) {
        CFRelease(adj);
    }
    t_in_sec_item--;
    return st;
}

static OSStatus
unixnu_SecItemUpdate(CFDictionaryRef query, CFDictionaryRef attributesToUpdate)
{
    if (g_disabled || !g_needs_kc_compat || t_in_sec_item > 0) {
        return SecItemUpdate(query, attributesToUpdate);
    }
    t_in_sec_item++;
    CFDictionaryRef adj = unixnu_adjust_kc_dict(attributesToUpdate);
    OSStatus st = SecItemUpdate(query, adj != NULL ? adj : attributesToUpdate);
    if (adj != NULL) {
        CFRelease(adj);
    }
    t_in_sec_item--;
    return st;
}

static CFDictionaryRef
unixnu_adjust_seckey_dict(CFDictionaryRef dict)
{
    if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID()) {
        return NULL;
    }
    CFTypeRef tok = CFDictionaryGetValue(dict, kSecAttrTokenID);
    bool is_sep = (tok != NULL && CFGetTypeID(tok) == CFStringGetTypeID() &&
                   CFEqual(tok, kSecAttrTokenIDSecureEnclave));
    CFDictionaryRef base_adj = unixnu_adjust_kc_dict(dict);
    CFTypeRef priv = CFDictionaryGetValue(dict, kSecPrivateKeyAttrs);
    CFDictionaryRef priv_adj = NULL;
    if (priv != NULL && CFGetTypeID(priv) == CFDictionaryGetTypeID()) {
        priv_adj = unixnu_adjust_kc_dict((CFDictionaryRef)priv);
    }
    if (!is_sep && base_adj == NULL && priv_adj == NULL) {
        return NULL;
    }
    CFMutableDictionaryRef copy = base_adj != NULL
                                      ? CFDictionaryCreateMutableCopy(NULL, 0, base_adj)
                                      : CFDictionaryCreateMutableCopy(NULL, 0, dict);
    if (base_adj != NULL) {
        CFRelease(base_adj);
    }
    if (copy != NULL) {
        if (is_sep) {
            CFDictionaryRemoveValue(copy, kSecAttrTokenID);
        }
        if (priv_adj != NULL) {
            CFDictionarySetValue(copy, kSecPrivateKeyAttrs, priv_adj);
        }
    }
    if (priv_adj != NULL) {
        CFRelease(priv_adj);
    }
    return copy;
}

static SecKeyRef
unixnu_SecKeyCreateRandomKey(CFDictionaryRef parameters, CFErrorRef *error)
{
    if (g_disabled || !g_needs_kc_compat || t_in_sec_item > 0) {
        return SecKeyCreateRandomKey(parameters, error);
    }
    t_in_sec_item++;
    CFDictionaryRef adj = unixnu_adjust_seckey_dict(parameters);
    SecKeyRef key = SecKeyCreateRandomKey(adj != NULL ? adj : parameters, error);
    if (adj != NULL) {
        CFRelease(adj);
    }
    t_in_sec_item--;
    return key;
}

DYLD_INTERPOSE(unixnu_SecItemAdd, SecItemAdd);
DYLD_INTERPOSE(unixnu_SecItemUpdate, SecItemUpdate);
DYLD_INTERPOSE(unixnu_SecKeyCreateRandomKey, SecKeyCreateRandomKey);

/* ============================================================================
 * Module 2 & 3: Default-On Loopback Anisette-v3 Relay, GSA 4-tuple, BAA
 *               Exemption, Strict HTTPS *.icloud.com Header Alignment,
 *               AppleAccount Absinthe Skip & APNs Token Helper
 * ============================================================================ */

static pthread_mutex_t g_ani_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_ani_url_cached[256] = "";
static int64_t g_ani_url_checked_ms = 0LL;
static NSDictionary *g_ani_hdrs_cached = nil;
static int64_t g_ani_hdrs_cached_ms = 0LL;

static bool
unixnu_read_anisette_url(char *out, size_t cap)
{
    if (g_disabled) {
        return false;
    }
    int64_t now = unixnu_monotonic_ms();
    pthread_mutex_lock(&g_ani_mu);
    if (g_ani_url_checked_ms != 0LL && (now - g_ani_url_checked_ms) < UNIXNU_AUTH_RETRY_TTL_MS) {
        bool ok = (g_ani_url_cached[0] != '\0');
        if (ok && out != NULL && cap > 0u) {
            strlcpy(out, g_ani_url_cached, cap);
        }
        pthread_mutex_unlock(&g_ani_mu);
        return ok;
    }
    pthread_mutex_unlock(&g_ani_mu);

    char url_buf[256];
    url_buf[0] = '\0';

    if (!unixnu_check_disable_sentinel()) {
        int fd = unixnu_open_retry(UNIXNU_AUTH_ANISETTE_URL_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            struct stat st;
            if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < 512) {
                char raw[512];
                ssize_t n = read(fd, raw, sizeof(raw) - 1u);
                if (n > 0) {
                    raw[n] = '\0';
                    /* If file explicitly says "off", rw_anisette_sanitize_url returns false -> disabled. */
                    (void)rw_anisette_sanitize_url(raw, url_buf, sizeof(url_buf));
                }
            }
            close(fd);
        } else if (errno == ENOENT) {
            /* Default ON: loopback unixnu-anisetted on 127.0.0.1:6969 with zero pre-created files. */
            strlcpy(url_buf, UNIXNU_AUTH_DEFAULT_ANISETTE_URL, sizeof(url_buf));
        }
    }

    pthread_mutex_lock(&g_ani_mu);
    strlcpy(g_ani_url_cached, url_buf, sizeof(g_ani_url_cached));
    g_ani_url_checked_ms = now;
    bool ok = (g_ani_url_cached[0] != '\0');
    if (ok && out != NULL && cap > 0u) {
        strlcpy(out, g_ani_url_cached, cap);
    }
    pthread_mutex_unlock(&g_ani_mu);
    return ok;
}

static bool
unixnu_is_gsa_url(NSURL *url)
{
    if (url == nil) {
        return false;
    }
    NSString *scheme = url.scheme.lowercaseString;
    NSString *host = url.host.lowercaseString;
    if (![scheme isEqualToString:@"https"] || host == nil) {
        return false;
    }
    return [host isEqualToString:@"gsa.apple.com"] ||
           [host isEqualToString:@"gsas.apple.com"] ||
           [host isEqualToString:@"idmsa.apple.com"];
}

static bool
unixnu_is_icloud_https_url(NSURL *url)
{
    if (url == nil) {
        return false;
    }
    NSString *scheme = url.scheme.lowercaseString;
    NSString *host = url.host.lowercaseString;
    if (![scheme isEqualToString:@"https"] || host == nil) {
        return false;
    }
    return [host isEqualToString:@"icloud.com"] || [host hasSuffix:@".icloud.com"];
}

static bool
unixnu_is_icloud_content_url(NSURL *url)
{
    if (url == nil) {
        return false;
    }
    NSString *host = url.host.lowercaseString;
    if (host == nil) {
        return false;
    }
    return [host isEqualToString:@"icloud-content.com"] || [host hasSuffix:@".icloud-content.com"];
}

static bool
unixnu_proc_wants_icloud_identity_align(void)
{
    static const char *const kProcs[] = {
        "accountsd", "appleaccountd", "Preferences", "ind", "familycircled", "cloudd",
    };
    for (size_t i = 0; i < sizeof(kProcs) / sizeof(kProcs[0]); i++) {
        if (strcmp(g_proc, kProcs[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool
unixnu_request_wants_aligned_identity(NSURL *url)
{
    return unixnu_is_gsa_url(url) ||
           (unixnu_proc_wants_icloud_identity_align() && unixnu_is_icloud_https_url(url));
}

static bool
unixnu_hdr_is_internal_key(NSString *key)
{
    const char *s = key.UTF8String;
    static const char kPrefix[] = "x-redwood-";
    if (s == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof(kPrefix) - 1u; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\0' || (c >= 'A' && c <= 'Z')) {
            c = (unsigned char)(c + ('a' - 'A'));
        }
        if (c != (unsigned char)kPrefix[i]) {
            return false;
        }
    }
    return true;
}

static NSDictionary *
unixnu_loopback_anisette_get(const char *override_path, bool bypass_cache)
{
    char url_str[256];
    if (!unixnu_read_anisette_url(url_str, sizeof(url_str))) {
        return nil;
    }
    int64_t now = unixnu_monotonic_ms();
    if (!bypass_cache && override_path == NULL) {
        pthread_mutex_lock(&g_ani_mu);
        if (g_ani_hdrs_cached != nil && (now - g_ani_hdrs_cached_ms) < UNIXNU_AUTH_ANISETTE_TTL_MS) {
            NSDictionary *copy = g_ani_hdrs_cached;
            pthread_mutex_unlock(&g_ani_mu);
            return copy;
        }
        pthread_mutex_unlock(&g_ani_mu);
    }

    char host[128], path[128];
    uint16_t port = 0;
    if (!rw_anisette_parse_http_endpoint(url_str, host, sizeof(host), &port, path, sizeof(path))) {
        return nil;
    }
    if (!rw_anisette_is_loopback_url(url_str)) {
        return nil;
    }
    const char *req_path = (override_path != NULL && override_path[0] == '/') ? override_path : path;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return nil;
    }
    struct timeval tv = { .tv_sec = 4, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return nil;
    }
    char req[384];
    int req_len = snprintf(req, sizeof(req),
                           "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                           req_path, (unsigned)port);
    if (req_len <= 0 || send(fd, req, (size_t)req_len, 0) != req_len) {
        close(fd);
        return nil;
    }

    char resp[8192];
    size_t total = 0u;
    while (total + 1u < sizeof(resp)) {
        ssize_t r = recv(fd, resp + total, sizeof(resp) - 1u - total, 0);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            break;
        }
        total += (size_t)r;
    }
    close(fd);
    resp[total] = '\0';

    char *body = strstr(resp, "\r\n\r\n");
    if (body == NULL) {
        return nil;
    }
    body += 4;
    size_t body_len = total - (size_t)(body - resp);
    if (body_len < 2u) {
        return nil;
    }

    NSData *jsonData = [NSData dataWithBytes:body length:body_len];
    id parsed = [NSJSONSerialization JSONObjectWithData:jsonData options:0 error:nil];
    if (![parsed isKindOfClass:[NSDictionary class]]) {
        return nil;
    }
    NSDictionary *dict = (NSDictionary *)parsed;
    if (![dict[@"X-Apple-I-MD-M"] isKindOfClass:[NSString class]] ||
        ![dict[@"X-Apple-I-MD"] isKindOfClass:[NSString class]]) {
        return nil;
    }

    pthread_mutex_lock(&g_ani_mu);
    g_ani_hdrs_cached = [dict copy];
    g_ani_hdrs_cached_ms = now;
    pthread_mutex_unlock(&g_ani_mu);
    return g_ani_hdrs_cached;
}

/*
 * One-shot loopback JSON request used by the AMS provisioning leaves.  The
 * helper daemon owns all Apple-side state; these hooks only carry opaque
 * start/finish blobs.  Keep the response small and bounded like the anisette
 * header request above.
 */
static NSDictionary *
unixnu_loopback_json_request(const char *method, const char *path, NSData *body,
                             NSString *contentType)
{
    char url_str[256];
    if (!unixnu_read_anisette_url(url_str, sizeof(url_str))) {
        return nil;
    }
    char host[128], basePath[128];
    uint16_t port = 0u;
    if (!rw_anisette_parse_http_endpoint(url_str, host, sizeof(host), &port,
                                         basePath, sizeof(basePath)) ||
        !rw_anisette_is_loopback_url(url_str)) {
        return nil;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return nil;
    }
    struct timeval tv = { .tv_sec = 18, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return nil;
    }
    char header[1024];
    int headerLen = snprintf(header, sizeof(header),
                             "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nUser-Agent: UnixnuAnisette/1.0\r\n"
                             "Accept: application/json\r\nContent-Type: %s\r\nContent-Length: %lu\r\n"
                             "Connection: close\r\n\r\n",
                             method, path, (unsigned)port,
                             contentType != nil ? contentType.UTF8String : "application/json",
                             (unsigned long)(body != nil ? body.length : 0u));
    if (headerLen <= 0 || send(fd, header, (size_t)headerLen, 0) != headerLen ||
        (body != nil && body.length > 0u &&
         send(fd, body.bytes, body.length, 0) != (ssize_t)body.length)) {
        close(fd);
        return nil;
    }
    char resp[65536];
    size_t total = 0u;
    while (total + 1u < sizeof(resp)) {
        ssize_t got = recv(fd, resp + total, sizeof(resp) - 1u - total, 0);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        total += (size_t)got;
    }
    close(fd);
    resp[total] = '\0';
    char *sep = strstr(resp, "\r\n\r\n");
    char *statusLine = strstr(resp, " ");
    long status = strtol(statusLine != NULL ? statusLine + 1 : resp, NULL, 10);
    if (sep == NULL || status == 0L) {
        return nil;
    }
    char *bodyStart = sep + 4;
    size_t bodyLen = total - (size_t)(bodyStart - resp);
    if (bodyLen == 0u) {
        return status == 204L ? (NSDictionary *)@{} : nil;
    }
    NSData *jsonData = [NSData dataWithBytes:bodyStart length:bodyLen];
    id parsed = [NSJSONSerialization JSONObjectWithData:jsonData options:0 error:nil];
    return [parsed isKindOfClass:[NSDictionary class]] ? (NSDictionary *)parsed : nil;
}

static NSDictionary *
unixnu_loopback_post_json(const char *path, NSData *body, NSString *contentType)
{
    return unixnu_loopback_json_request("POST", path, body, contentType);
}

static NSDictionary *
unixnu_loopback_get_json(const char *path, bool bypass_cache)
{
    (void)bypass_cache;
    return unixnu_loopback_json_request("GET", path, nil, nil);
}

static NSDictionary *
unixnu_fetch_anisette_headers(void)
{
    return unixnu_loopback_anisette_get(NULL, false);
}

/* --- Upstream AMSAnisette / AMSAnisetteProvisionTask relay leaves --- */

static _Thread_local int t_in_anisette_fetch = 0;

static bool
unixnu_ams_should_relay(void)
{
    char url[256];
    if (!unixnu_read_anisette_url(url, sizeof(url))) {
        return false;
    }
    return rw_anisette_is_loopback_url(url);
}

static uint64_t
unixnu_account_dsid(id account)
{
    if (account == nil) {
        return 0ULL;
    }
    SEL sel = sel_registerName("ams_DSID");
    if (![account respondsToSelector:sel]) {
        return 0ULL;
    }
    id value = ((id (*)(id, SEL))objc_msgSend)(account, sel);
    if ([value isKindOfClass:[NSNumber class]]) {
        return [(NSNumber *)value unsignedLongLongValue];
    }
    if ([value isKindOfClass:[NSString class]]) {
        return strtoull([(NSString *)value UTF8String], NULL, 10);
    }
    return 0ULL;
}

static NSData *(*orig_ams_prov_start)(id, SEL, uint32_t *, NSError *__autoreleasing *);
static NSData *
hook_ams_prov_start(id self, SEL _cmd, uint32_t *outSessionID, NSError *__autoreleasing *error)
{
    NSData *spim = nil;
    long type = 0L;
    uint64_t dsid = 0ULL;
    if ([self respondsToSelector:sel_registerName("type")]) {
        type = ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("type"));
    }
    if ([self respondsToSelector:sel_registerName("account")]) {
        dsid = unixnu_account_dsid(((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("account")));
    }
    if ([self respondsToSelector:sel_registerName("data")]) {
        id dataObj = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("data"));
        if ([dataObj isKindOfClass:[NSData class]]) {
            spim = (NSData *)dataObj;
        }
    }
    bool relay = unixnu_ams_should_relay() && spim.length > 0u &&
                 (type == 2L || (type == 1L && dsid > 0ULL && dsid != UINT64_MAX &&
                                 dsid != (UINT64_MAX - 1ULL)));
    if (!relay) {
        return orig_ams_prov_start != NULL ? orig_ams_prov_start(self, _cmd, outSessionID, error) : nil;
    }

    NSString *suffix = (type == 2L)
        ? @"/store/start"
        : [NSString stringWithFormat:@"/md/start?dsid=%llu", (unsigned long long)dsid];
    NSDictionary *parsed = unixnu_loopback_post_json(suffix.UTF8String, spim, @"application/octet-stream");
    uint32_t sessionID = 0u;
    NSData *cpim = nil;
    if (parsed != nil) {
        id sid = parsed[@"session_id"];
        id cpimB64 = parsed[@"cpim"];
        if ([sid isKindOfClass:[NSNumber class]]) {
            sessionID = [(NSNumber *)sid unsignedIntValue];
        }
        if ([cpimB64 isKindOfClass:[NSString class]]) {
            cpim = [[NSData alloc] initWithBase64EncodedString:(NSString *)cpimB64
                                                       options:NSDataBase64DecodingIgnoreUnknownCharacters];
        }
    }
    if (sessionID == 0u || cpim.length == 0u) {
        unixnu_boot_log("unixnu_ios_auth[%s]: AMSAnisetteProvisionTask start FAIL type=%ld dsid=%llu\n",
                        g_proc, type, (unsigned long long)dsid);
        if (error != NULL) {
            *error = [NSError errorWithDomain:@"AMSErrorDomain" code:307
                                     userInfo:@{NSLocalizedDescriptionKey: @"unixnu anisetted start provisioning failed"}];
        }
        return nil;
    }
    if (outSessionID != NULL) {
        *outSessionID = sessionID;
    }
    if (error != NULL) {
        *error = nil;
    }
    unixnu_boot_log("unixnu_ios_auth[%s]: AMSAnisetteProvisionTask start OK type=%ld dsid=%llu sid=%u spim=%lu cpim=%lu\n",
                    g_proc, type, (unsigned long long)dsid, sessionID,
                    (unsigned long)spim.length, (unsigned long)cpim.length);
    return cpim;
}

static BOOL (*orig_ams_prov_finish)(id, SEL, id, uint32_t, NSError *__autoreleasing *);
static BOOL
hook_ams_prov_finish(id self, SEL _cmd, id result, uint32_t sessionID, NSError *__autoreleasing *error)
{
    long type = 0L;
    uint64_t dsid = 0ULL;
    if ([self respondsToSelector:sel_registerName("type")]) {
        type = ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("type"));
    }
    if ([self respondsToSelector:sel_registerName("account")]) {
        dsid = unixnu_account_dsid(((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("account")));
    }
    bool relay = unixnu_ams_should_relay() && sessionID > 0u &&
                 (type == 2L || (type == 1L && dsid > 0ULL && dsid != UINT64_MAX &&
                                 dsid != (UINT64_MAX - 1ULL)));
    if (!relay) {
        return orig_ams_prov_finish != NULL ? orig_ams_prov_finish(self, _cmd, result, sessionID, error) : NO;
    }

    id obj = (result != nil && [result respondsToSelector:sel_registerName("object")])
        ? ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("object")) : nil;
    NSDictionary *dict = [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
    id si = dict[@"settingInfo"];
    id tk = dict[@"transportKey"];
    NSString *siStr = [si isKindOfClass:[NSString class]] ? (NSString *)si
        : ([si isKindOfClass:[NSData class]] ? [(NSData *)si base64EncodedStringWithOptions:0] : nil);
    NSString *tkStr = [tk isKindOfClass:[NSString class]] ? (NSString *)tk
        : ([tk isKindOfClass:[NSData class]] ? [(NSData *)tk base64EncodedStringWithOptions:0] : nil);
    if (siStr.length == 0u || tkStr.length == 0u) {
        unixnu_boot_log("unixnu_ios_auth[%s]: AMSAnisetteProvisionTask finish missing settingInfo/transportKey\n", g_proc);
        if (error != NULL) {
            *error = [NSError errorWithDomain:@"AMSErrorDomain" code:307
                                     userInfo:@{NSLocalizedDescriptionKey: @"unixnu anisetted finish provisioning failed"}];
        }
        return NO;
    }

    NSDictionary *payload = @{@"settingInfo": siStr, @"transportKey": tkStr};
    NSData *body = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
    NSString *suffix = (type == 2L)
        ? [NSString stringWithFormat:@"/store/finish?session_id=%u", sessionID]
        : [NSString stringWithFormat:@"/md/finish?dsid=%llu&session_id=%u",
           (unsigned long long)dsid, sessionID];
    NSDictionary *response = unixnu_loopback_post_json(suffix.UTF8String, body, @"application/json");
    if (response == nil) {
        unixnu_boot_log("unixnu_ios_auth[%s]: AMSAnisetteProvisionTask finish FAIL type=%ld dsid=%llu sid=%u\n",
                        g_proc, type, (unsigned long long)dsid, sessionID);
        if (error != NULL) {
            *error = [NSError errorWithDomain:@"AMSErrorDomain" code:307
                                     userInfo:@{NSLocalizedDescriptionKey: @"unixnu anisetted finish provisioning failed"}];
        }
        return NO;
    }
    if (error != NULL) {
        *error = nil;
    }
    unixnu_boot_log("unixnu_ios_auth[%s]: AMSAnisetteProvisionTask finish OK type=%ld dsid=%llu sid=%u\n",
                    g_proc, type, (unsigned long long)dsid, sessionID);
    return YES;
}

static id (*orig_ams_anisette_ihdrs)(id, SEL, id, id, long);
static id
hook_ams_anisette_ihdrs(id self, SEL _cmd, id req, id account, long type)
{
    if (unixnu_ams_should_relay() && type == 1L) {
        uint64_t dsid = unixnu_account_dsid(account);
        if (dsid > 0ULL && dsid != UINT64_MAX && dsid != (UINT64_MAX - 1ULL)) {
            NSString *suffix = [NSString stringWithFormat:@"/md?dsid=%llu", (unsigned long long)dsid];
            NSDictionary *headers = unixnu_loopback_get_json(suffix.UTF8String, true);
            if (headers != nil) {
                id otp = headers[@"X-Apple-MD"];
                id mid = headers[@"X-Apple-MD-M"];
                if ([otp isKindOfClass:[NSString class]] && [(NSString *)otp length] > 0u &&
                    [mid isKindOfClass:[NSString class]] && [(NSString *)mid length] > 0u) {
                    unixnu_boot_log("unixnu_ios_auth[%s]: AMSAnisette type=1 headers dsid=%llu\n",
                                    g_proc, (unsigned long long)dsid);
                    return @{@"X-Apple-MD": otp, @"X-Apple-MD-M": mid};
                }
                return @{};
            }
        }
    }
    return orig_ams_anisette_ihdrs != NULL ? orig_ams_anisette_ihdrs(self, _cmd, req, account, type) : nil;
}

static id (*orig_ams_ani_handle_action)(id, SEL, id, id, id, long, id);
static id
hook_ams_ani_handle_action(id self, SEL _cmd, id actionName, id actionData, id account, long type, id bag)
{
    unixnu_boot_log("unixnu_ios_auth[%s]: AMSAnisette _handleActionName hit type=%ld\n", g_proc, type);
    return orig_ams_ani_handle_action != NULL
        ? orig_ams_ani_handle_action(self, _cmd, actionName, actionData, account, type, bag) : nil;
}

static pthread_mutex_t g_ams_reprov_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_ams_last_reprov[4] = {0LL, 0LL, 0LL, 0LL};

static bool
unixnu_ams_trigger_erase(long type, id account)
{
    if (t_in_anisette_fetch > 0 || (type != 1L && type != 2L) || !unixnu_ams_should_relay()) {
        return false;
    }
    uint64_t dsid = (type == 1L) ? unixnu_account_dsid(account) : 0ULL;
    if (type == 1L && (dsid == 0ULL || dsid == UINT64_MAX || dsid == (UINT64_MAX - 1ULL))) {
        return false;
    }
    int64_t now = unixnu_monotonic_ms();
    pthread_mutex_lock(&g_ams_reprov_mu);
    bool allow = (now - g_ams_last_reprov[type]) >= 15000LL;
    if (allow) {
        g_ams_last_reprov[type] = now;
    }
    pthread_mutex_unlock(&g_ams_reprov_mu);
    if (!allow) {
        return false;
    }
    NSString *suffix = (type == 2L)
        ? @"/store/erase"
        : [NSString stringWithFormat:@"/md/erase?dsid=%llu", (unsigned long long)dsid];
    return unixnu_loopback_post_json(suffix.UTF8String, nil, nil) != nil;
}

static id (*orig_ams_ani_erase)(id, SEL, long, id);
static id
hook_ams_ani_erase(id self, SEL _cmd, long type, id account)
{
    if (unixnu_ams_trigger_erase(type, account)) {
        unixnu_boot_log("unixnu_ios_auth[%s]: AMSAnisette local erase OK type=%ld\n", g_proc, type);
        Class actionCls = objc_getClass("AMSURLAction");
        if (actionCls != Nil) {
            SEL retrySel = sel_registerName("retryAction");
            if ([actionCls respondsToSelector:retrySel]) {
                return ((id (*)(id, SEL))objc_msgSend)((id)actionCls, retrySel);
            }
        }
    }
    return orig_ams_ani_erase != NULL ? orig_ams_ani_erase(self, _cmd, type, account) : nil;
}

static id (*orig_ams_ani_sync)(id, SEL, id, long, id, id);
static id
hook_ams_ani_sync(id self, SEL _cmd, id actionData, long type, id account, id bag)
{
    if (unixnu_ams_trigger_erase(type, account)) {
        unixnu_boot_log("unixnu_ios_auth[%s]: AMSAnisette local sync erase OK type=%ld\n", g_proc, type);
        Class actionCls = objc_getClass("AMSURLAction");
        if (actionCls != Nil) {
            SEL retrySel = sel_registerName("retryAction");
            if ([actionCls respondsToSelector:retrySel]) {
                return ((id (*)(id, SEL))objc_msgSend)((id)actionCls, retrySel);
            }
        }
    }
    return orig_ams_ani_sync != NULL ? orig_ams_ani_sync(self, _cmd, actionData, type, account, bag) : nil;
}

static id
unixnu_build_ak_anisette_data(NSDictionary *hdrs)
{
    if (hdrs == nil) {
        return nil;
    }
    Class cls = objc_getClass("AKAnisetteData");
    if (cls == Nil) {
        return nil;
    }
    id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
    obj = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("init"));
    if (obj == nil) {
        return nil;
    }
    NSString *mid = hdrs[@"X-Apple-I-MD-M"];
    NSString *otp = hdrs[@"X-Apple-I-MD"];
    NSString *rinfoStr = [hdrs[@"X-Apple-I-MD-RINFO"] description];
    uint64_t rinfo = rw_anisette_parse_rinfo(rinfoStr.UTF8String);
    if ([obj respondsToSelector:sel_registerName("setMachineID:")]) {
        ((void (*)(id, SEL, id))objc_msgSend)(obj, sel_registerName("setMachineID:"), mid);
    }
    if ([obj respondsToSelector:sel_registerName("setOneTimePassword:")]) {
        ((void (*)(id, SEL, id))objc_msgSend)(obj, sel_registerName("setOneTimePassword:"), otp);
    }
    if ([obj respondsToSelector:sel_registerName("setRoutingInfo:")]) {
        ((void (*)(id, SEL, uint64_t))objc_msgSend)(obj, sel_registerName("setRoutingInfo:"), rinfo);
    }
    return obj;
}

static bool
unixnu_reprovision_cooldown_allow(int64_t now_ms, int64_t last_ms, int64_t cooldown_ms)
{
    if (last_ms <= 0 || now_ms < last_ms) {
        return true;
    }
    return (uint64_t)(now_ms - last_ms) >= (uint64_t)cooldown_ms;
}

static int64_t g_ani_reprov_last_ms = 0LL;

static bool
unixnu_reprovision_anisette(void)
{
    int64_t now_ms = unixnu_monotonic_ms();
    int64_t last_ms = __atomic_load_n(&g_ani_reprov_last_ms, __ATOMIC_ACQUIRE);
    if (!unixnu_reprovision_cooldown_allow(now_ms, last_ms, 15000LL)) {
        return unixnu_fetch_anisette_headers() != nil;
    }
    if (!__atomic_compare_exchange_n(&g_ani_reprov_last_ms, &last_ms, now_ms,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return unixnu_fetch_anisette_headers() != nil;
    }
    return unixnu_loopback_anisette_get("/reprovision", true) != nil;
}

static id
unixnu_build_ak_attestation_data(NSDictionary *hdrs)
{
    if (hdrs == nil) {
        return nil;
    }
    Class cls = objc_getClass("AKAttestationData");
    if (cls == Nil) {
        return nil;
    }
    NSMutableDictionary *attDict = [NSMutableDictionary dictionaryWithCapacity:4];
    static NSString *const kAttKeys[] = {
        @"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU",
    };
    for (size_t i = 0; i < sizeof(kAttKeys) / sizeof(kAttKeys[0]); i++) {
        id v = hdrs[kAttKeys[i]];
        if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
            attDict[kAttKeys[i]] = v;
        }
    }
    if (attDict[@"X-Apple-I-MD"] == nil || attDict[@"X-Apple-I-MD-M"] == nil) {
        return nil;
    }
    id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
    if (obj == nil || ![obj respondsToSelector:sel_registerName("initWithDictionary:")]) {
        return nil;
    }
    return ((id (*)(id, SEL, id))objc_msgSend)(obj, sel_registerName("initWithDictionary:"), attDict);
}

static void
unixnu_apply_gsa_identity_to_request(NSMutableURLRequest *req, bool include_md)
{
    if (req == nil || ![req isKindOfClass:[NSMutableURLRequest class]]) {
        return;
    }
    NSURL *url = req.URL;
    if (!unixnu_request_wants_aligned_identity(url)) {
        return;
    }
    NSDictionary *hdrs = unixnu_fetch_anisette_headers();
    if (hdrs == nil) {
        return;
    }
    NSString *mid = hdrs[@"X-Apple-I-MD-M"];
    NSString *otp = hdrs[@"X-Apple-I-MD"];
    NSString *lu = hdrs[@"X-Apple-I-MD-LU"];
    NSString *rinfo = [hdrs[@"X-Apple-I-MD-RINFO"] description];
    NSString *gsaClient = hdrs[@"X-UniXNU-GSA-Client-Info"] ?: hdrs[@"X-MMe-Client-Info"];
    NSString *gsaDevId = hdrs[@"X-UniXNU-GSA-Device-Id"] ?: hdrs[@"X-Mme-Device-Id"];

    if (include_md) {
        if (mid.length > 0) [req setValue:mid forHTTPHeaderField:@"X-Apple-I-MD-M"];
        if (otp.length > 0) [req setValue:otp forHTTPHeaderField:@"X-Apple-I-MD"];
        if (rinfo.length > 0) [req setValue:rinfo forHTTPHeaderField:@"X-Apple-I-MD-RINFO"];
    }
    if (lu.length > 0) {
        [req setValue:lu forHTTPHeaderField:@"X-Apple-I-MD-LU"];
    }
    if (gsaClient.length > 0) {
        [req setValue:gsaClient forHTTPHeaderField:@"X-MMe-Client-Info"];
    }
    if (gsaDevId.length > 0) {
        [req setValue:gsaDevId forHTTPHeaderField:@"X-Mme-Device-Id"];
        if ([req valueForHTTPHeaderField:@"X-Apple-I-Provisioning-Device-Id"] != nil) {
            [req setValue:gsaDevId forHTTPHeaderField:@"X-Apple-I-Provisioning-Device-Id"];
        }
        if (unixnu_is_icloud_https_url(url)) {
            [req setValue:gsaDevId forHTTPHeaderField:@"Device-UDID"];
            if ([req valueForHTTPHeaderField:@"X-Apple-Device-Id"] != nil) {
                [req setValue:gsaDevId forHTTPHeaderField:@"X-Apple-Device-Id"];
            }
            if ([req valueForHTTPHeaderField:@"X-Client-UDID"] != nil) {
                [req setValue:gsaDevId forHTTPHeaderField:@"X-Client-UDID"];
            }
        }
    }
}

/* --- AKNativeAnisetteService hooks --- */

static void (*orig_nat_fetch_anisette)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_nat_fetch_anisette(id self, SEL _cmd, BOOL shouldProvision, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSDictionary *hdrs = unixnu_fetch_anisette_headers();
            id data = unixnu_build_ak_anisette_data(hdrs);
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_nat_fetch_anisette, __ATOMIC_ACQUIRE);
            if (fn != NULL) {
                fn(self, _cmd, shouldProvision, cb);
            } else {
                cb(nil, nil);
            }
        });
        return;
    }
    void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) =
        __atomic_load_n(&orig_nat_fetch_anisette, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, shouldProvision, completion);
    }
}

static void (*orig_nat_prov)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_nat_prov(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(BOOL, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_fetch_anisette_headers() != nil) {
                cb(YES, nil);
                return;
            }
            void (*fn)(id, SEL, void (^)(BOOL, NSError *)) =
                __atomic_load_n(&orig_nat_prov, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, cb);
            else cb(NO, nil);
        });
        return;
    }
    void (*fn)(id, SEL, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_nat_prov, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, completion);
    }
}

static void (*orig_nat_sync)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_nat_sync(id self, SEL _cmd, id simData, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(BOOL, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_fetch_anisette_headers() != nil) {
                cb(YES, nil);
                return;
            }
            void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) =
                __atomic_load_n(&orig_nat_sync, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, simData, cb);
            else cb(NO, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_nat_sync, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, simData, completion);
    }
}

static void (*orig_nat_erase)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_nat_erase(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(BOOL, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_reprovision_anisette()) {
                if (cb != nil) cb(YES, nil);
                return;
            }
            void (*fn)(id, SEL, void (^)(BOOL, NSError *)) =
                __atomic_load_n(&orig_nat_erase, __ATOMIC_ACQUIRE);
            if (fn != NULL) {
                fn(self, _cmd, cb);
            } else if (cb != nil) {
                cb(NO, nil);
            }
        });
        return;
    }
    void (*fn)(id, SEL, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_nat_erase, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, completion);
    }
}

static BOOL (*orig_nat_vm_baa_exempt)(id, SEL);
static BOOL
hook_nat_vm_baa_exempt(id self, SEL _cmd)
{
    char url[256];
    if (unixnu_read_anisette_url(url, sizeof(url))) {
        return YES;
    }
    BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_nat_vm_baa_exempt, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd) : NO;
}

static void (*orig_nat_legacy)(id, SEL, id, void (^)(id, NSError *));
static void
hook_nat_legacy(id self, SEL _cmd, id dsid, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, id, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_nat_legacy, __ATOMIC_ACQUIRE);
            if (fn != NULL) {
                fn(self, _cmd, dsid, cb);
            } else {
                cb(nil, nil);
            }
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(id, NSError *)) =
        __atomic_load_n(&orig_nat_legacy, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, dsid, completion);
    }
}

static void (*orig_nat_att_req)(id, SEL, id, void (^)(id, NSError *));
static id unixnu_build_ak_baa_attestation_data(NSDictionary *hdrs);
static void
hook_nat_att_req(id self, SEL _cmd, id reqData, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_baa_attestation_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, id, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_nat_att_req, __ATOMIC_ACQUIRE);
            if (fn != NULL) {
                fn(self, _cmd, reqData, cb);
            } else {
                cb(nil, nil);
            }
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(id, NSError *)) =
        __atomic_load_n(&orig_nat_att_req, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, reqData, completion);
    }
}

static bool
unixnu_baa_has_mid_otp(id obj)
{
    if (obj == nil) {
        return false;
    }
    SEL midSel = sel_registerName("machineID");
    SEL otpSel = sel_registerName("oneTimePassword");
    if (![obj respondsToSelector:midSel] || ![obj respondsToSelector:otpSel]) {
        return false;
    }
    id mid = ((id (*)(id, SEL))objc_msgSend)(obj, midSel);
    id otp = ((id (*)(id, SEL))objc_msgSend)(obj, otpSel);
    return [mid isKindOfClass:[NSString class]] && [(NSString *)mid length] > 0 &&
           [otp isKindOfClass:[NSString class]] && [(NSString *)otp length] > 0;
}

static void
unixnu_baa_fill_from_hdrs(id baa, NSDictionary *hdrs)
{
    if (baa == nil || hdrs == nil) {
        return;
    }
    id mid = hdrs[@"X-Apple-I-MD-M"];
    id otp = hdrs[@"X-Apple-I-MD"];
    if (![mid isKindOfClass:[NSString class]] || [(NSString *)mid length] == 0 ||
        ![otp isKindOfClass:[NSString class]] || [(NSString *)otp length] == 0) {
        return;
    }
    NSString *rinfoStr = [hdrs[@"X-Apple-I-MD-RINFO"] isKindOfClass:[NSString class]]
        ? (NSString *)hdrs[@"X-Apple-I-MD-RINFO"] : nil;
    uint64_t rinfo = rw_anisette_parse_rinfo(rinfoStr.UTF8String);
    SEL setMid = sel_registerName("setMachineID:");
    SEL setOtp = sel_registerName("setOneTimePassword:");
    SEL setRi = sel_registerName("setRoutingInfo:");
    SEL setExcl = sel_registerName("setClientOrHostExcludesBAA:");
    if ([baa respondsToSelector:setMid]) {
        ((void (*)(id, SEL, id))objc_msgSend)(baa, setMid, mid);
    }
    if ([baa respondsToSelector:setOtp]) {
        ((void (*)(id, SEL, id))objc_msgSend)(baa, setOtp, otp);
    }
    if ([baa respondsToSelector:setRi]) {
        ((void (*)(id, SEL, uint64_t))objc_msgSend)(baa, setRi, rinfo);
    }
    if ([baa respondsToSelector:setExcl]) {
        ((void (*)(id, SEL, BOOL))objc_msgSend)(baa, setExcl, YES);
    }
}

static id
unixnu_build_ak_baa_attestation_data(NSDictionary *hdrs)
{
    id anisette = unixnu_build_ak_anisette_data(hdrs);
    if (anisette == nil) {
        return nil;
    }
    Class cls = objc_getClass("AKBAAAttestationData");
    if (cls == Nil) {
        return nil;
    }
    id allocObj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
    id baa = allocObj != nil ? ((id (*)(id, SEL))objc_msgSend)(allocObj, sel_registerName("init")) : nil;
    if (baa == nil) {
        return nil;
    }
    SEL updSel = sel_registerName("updateFromAnisetteData:");
    if ([baa respondsToSelector:updSel]) {
        ((void (*)(id, SEL, id))objc_msgSend)(baa, updSel, anisette);
    } else {
        NSString *mid = hdrs[@"X-Apple-I-MD-M"];
        NSString *otp = hdrs[@"X-Apple-I-MD"];
        NSString *rinfoStr = [hdrs[@"X-Apple-I-MD-RINFO"] isKindOfClass:[NSString class]]
            ? (NSString *)hdrs[@"X-Apple-I-MD-RINFO"] : nil;
        uint64_t rinfo = rw_anisette_parse_rinfo(rinfoStr.UTF8String);
        SEL setMid = sel_registerName("setMachineID:");
        SEL setOtp = sel_registerName("setOneTimePassword:");
        SEL setRi = sel_registerName("setRoutingInfo:");
        if ([baa respondsToSelector:setMid]) {
            ((void (*)(id, SEL, id))objc_msgSend)(baa, setMid, mid);
        }
        if ([baa respondsToSelector:setOtp]) {
            ((void (*)(id, SEL, id))objc_msgSend)(baa, setOtp, otp);
        }
        if ([baa respondsToSelector:setRi]) {
            ((void (*)(id, SEL, uint64_t))objc_msgSend)(baa, setRi, rinfo);
        }
    }
    SEL exclSel = sel_registerName("setClientOrHostExcludesBAA:");
    if ([baa respondsToSelector:exclSel]) {
        ((void (*)(id, SEL, BOOL))objc_msgSend)(baa, exclSel, YES);
    }
    return baa;
}

static bool
unixnu_baa_should_exclude(void)
{
    if (g_disabled || g_proc[0] == '\0') {
        return false;
    }
    static const char *const kBaaProcs[] = {
        "akd", "Preferences", "appleaccountd", "accountsd", "ind", "familycircled",
    };
    for (size_t i = 0; i < sizeof(kBaaProcs) / sizeof(kBaaProcs[0]); i++) {
        if (strcmp(g_proc, kBaaProcs[i]) == 0) {
            char url[256];
            return unixnu_read_anisette_url(url, sizeof(url));
        }
    }
    return false;
}

static _Thread_local int t_in_baa_hook = 0;

static void (*orig_baa_update_from_anisette)(id, SEL, id);
static void
hook_baa_update_from_anisette(id self, SEL _cmd, id anisetteData)
{
    void (*fn)(id, SEL, id) = __atomic_load_n(&orig_baa_update_from_anisette, __ATOMIC_ACQUIRE);
    if (fn == NULL || t_in_baa_hook > 0 || !unixnu_baa_should_exclude()) {
        if (fn != NULL) {
            fn(self, _cmd, anisetteData);
        }
        return;
    }
    t_in_baa_hook++;
    void (*orig_fn)(id, SEL, id) = fn;
    id useData = anisetteData;
    NSDictionary *hdrs = nil;
    if (!unixnu_baa_has_mid_otp(useData)) {
        hdrs = unixnu_fetch_anisette_headers();
        id made = unixnu_build_ak_anisette_data(hdrs);
        if (made != nil) {
            useData = made;
        }
    }
    if (orig_fn != NULL) {
        orig_fn(self, _cmd, useData);
    }
    if (!unixnu_baa_has_mid_otp(self)) {
        if (hdrs == nil) {
            hdrs = unixnu_fetch_anisette_headers();
        }
        unixnu_baa_fill_from_hdrs(self, hdrs);
    }
    t_in_baa_hook--;
}

static void (*orig_baa_encode_with_coder)(id, SEL, id);
static void
hook_baa_encode_with_coder(id self, SEL _cmd, id coder)
{
    void (*fn)(id, SEL, id) = __atomic_load_n(&orig_baa_encode_with_coder, __ATOMIC_ACQUIRE);
    if (t_in_baa_hook == 0 && unixnu_baa_should_exclude() && !unixnu_baa_has_mid_otp(self)) {
        t_in_baa_hook++;
        unixnu_baa_fill_from_hdrs(self, unixnu_fetch_anisette_headers());
        t_in_baa_hook--;
    }
    if (fn != NULL) {
        fn(self, _cmd, coder);
    }
}

static bool
unixnu_baa_headers_need_fill(NSDictionary *hdrs)
{
    if (![hdrs isKindOfClass:[NSDictionary class]]) {
        return true;
    }
    id md = hdrs[@"X-Apple-I-MD"];
    id mdm = hdrs[@"X-Apple-I-MD-M"];
    id rinfo = hdrs[@"X-Apple-I-MD-RINFO"];
    bool hasMd = [md isKindOfClass:[NSString class]] && [(NSString *)md length] > 0;
    bool hasMdm = [mdm isKindOfClass:[NSString class]] && [(NSString *)mdm length] > 0;
    bool hasRinfo = ([rinfo isKindOfClass:[NSString class]] && [(NSString *)rinfo length] > 0) ||
                    [rinfo isKindOfClass:[NSNumber class]];
    return !hasMd || !hasMdm || !hasRinfo;
}

static NSDictionary *(*orig_baa_all_headers)(id, SEL);
static NSDictionary *
hook_baa_all_headers(id self, SEL _cmd)
{
    NSDictionary *(*fn)(id, SEL) = __atomic_load_n(&orig_baa_all_headers, __ATOMIC_ACQUIRE);
    bool active = (t_in_baa_hook == 0) && unixnu_baa_should_exclude();
    if (!active) {
        return fn != NULL ? fn(self, _cmd) : nil;
    }
    t_in_baa_hook++;
    NSDictionary *hdrs = nil;
    if (!unixnu_baa_has_mid_otp(self)) {
        hdrs = unixnu_fetch_anisette_headers();
        unixnu_baa_fill_from_hdrs(self, hdrs);
    }
    NSDictionary *origDict = fn != NULL ? fn(self, _cmd) : nil;
    if (unixnu_baa_headers_need_fill(origDict)) {
        if (hdrs == nil) {
            hdrs = unixnu_fetch_anisette_headers();
        }
        if (hdrs != nil) {
            NSMutableDictionary *result = [origDict isKindOfClass:[NSDictionary class]]
                ? [origDict mutableCopy]
                : [NSMutableDictionary dictionaryWithCapacity:hdrs.count];
            for (NSString *key in hdrs) {
                if (![key isKindOfClass:[NSString class]] || unixnu_hdr_is_internal_key(key)) {
                    continue;
                }
                id value = hdrs[key];
                if ([value isKindOfClass:[NSString class]] && [(NSString *)value length] > 0) {
                    result[key] = value;
                }
            }
            origDict = [result copy];
        }
    }
    t_in_baa_hook--;
    return origDict;
}

/* --- BAA Exemption (AKDevice + AKStrongDeviceIdentitySigner) --- */

static BOOL (*orig_ak_device_strong_id)(id, SEL);
static BOOL
hook_ak_device_strong_id(id self, SEL _cmd)
{
    char url[256];
    if (unixnu_read_anisette_url(url, sizeof(url))) {
        return NO;
    }
    BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_ak_device_strong_id, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd) : NO;
}

static void (*orig_ak_should_exclude_baa)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_ak_should_exclude_baa(id self, SEL _cmd, id procName, id hostName, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (unixnu_read_anisette_url(url, sizeof(url))) {
        if (completion != nil) {
            void (^cb)(BOOL, NSError *) = [completion copy];
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                cb(YES, nil);
            });
        }
        return;
    }
    void (*fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) =
        __atomic_load_n(&orig_ak_should_exclude_baa, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, procName, hostName, completion);
    }
}

/* --- AKAnisetteProvisioningService XPC delegate hooks (inside akd) --- */

static void (*orig_svc_fetch)(id, SEL, id, BOOL, void (^)(id, NSError *));
static void
hook_svc_fetch(id self, SEL _cmd, id ctx, BOOL prov, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, id, BOOL, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_svc_fetch, __ATOMIC_ACQUIRE);
            if (fn != NULL) {
                fn(self, _cmd, ctx, prov, cb);
            } else {
                cb(nil, nil);
            }
        });
        return;
    }
    void (*fn)(id, SEL, id, BOOL, void (^)(id, NSError *)) = __atomic_load_n(&orig_svc_fetch, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, ctx, prov, completion);
    }
}

static void (*orig_svc_fetch_dev)(id, SEL, BOOL, id, void (^)(id, NSError *));
static void
hook_svc_fetch_dev(id self, SEL _cmd, BOOL prov, id device, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, BOOL, id, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_svc_fetch_dev, __ATOMIC_ACQUIRE);
            if (fn != NULL) {
                fn(self, _cmd, prov, device, cb);
            } else {
                cb(nil, nil);
            }
        });
        return;
    }
    void (*fn)(id, SEL, BOOL, id, void (^)(id, NSError *)) =
        __atomic_load_n(&orig_svc_fetch_dev, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, prov, device, completion);
    }
}

static void (*orig_svc_prov_ctx)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_prov_ctx(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(BOOL, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_fetch_anisette_headers() != nil) {
                cb(YES, nil);
                return;
            }
            void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) =
                __atomic_load_n(&orig_svc_prov_ctx, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, ctx, cb);
            else cb(NO, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_svc_prov_ctx, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, ctx, completion);
    }
}

static void (*orig_svc_prov_dev)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_prov_dev(id self, SEL _cmd, id dev, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(BOOL, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_fetch_anisette_headers() != nil) {
                cb(YES, nil);
                return;
            }
            void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) =
                __atomic_load_n(&orig_svc_prov_dev, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, dev, cb);
            else cb(NO, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_svc_prov_dev, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, dev, completion);
    }
}

static void (*orig_svc_sync_ctx)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_svc_sync_ctx(id self, SEL _cmd, id ctx, id simData, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(BOOL, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_fetch_anisette_headers() != nil) {
                cb(YES, nil);
                return;
            }
            void (*fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) =
                __atomic_load_n(&orig_svc_sync_ctx, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, ctx, simData, cb);
            else cb(NO, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_svc_sync_ctx, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, ctx, simData, completion);
    }
}

static void (*orig_svc_sync_dev)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_svc_sync_dev(id self, SEL _cmd, id simData, id dev, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(BOOL, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_fetch_anisette_headers() != nil) {
                cb(YES, nil);
                return;
            }
            void (*fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) =
                __atomic_load_n(&orig_svc_sync_dev, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, simData, dev, cb);
            else cb(NO, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_svc_sync_dev, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, simData, dev, completion);
    }
}

static void (*orig_svc_erase_dev)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_erase_dev(id self, SEL _cmd, id dev, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(BOOL, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_reprovision_anisette()) {
                cb(YES, nil);
                return;
            }
            void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) =
                __atomic_load_n(&orig_svc_erase_dev, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, dev, cb);
            else cb(NO, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_svc_erase_dev, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, dev, completion);
    }
}

static void (*orig_svc_reset_id)(id, SEL, void (^)(NSError *));
static void
hook_svc_reset_id(id self, SEL _cmd, void (^completion)(NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_reprovision_anisette()) {
                cb(nil);
                return;
            }
            void (*fn)(id, SEL, void (^)(NSError *)) =
                __atomic_load_n(&orig_svc_reset_id, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, cb);
            else cb(nil);
        });
        return;
    }
    void (*fn)(id, SEL, void (^)(NSError *)) = __atomic_load_n(&orig_svc_reset_id, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, completion);
    }
}

static void (*orig_svc_set_time_adj)(id, SEL, id, void (^)(uint64_t, NSError *));
static void
hook_svc_set_time_adj(id self, SEL _cmd, id serverTime, void (^completion)(uint64_t, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(uint64_t, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            cb(1ULL, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(uint64_t, NSError *)) =
        __atomic_load_n(&orig_svc_set_time_adj, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, serverTime, completion);
    }
}

static void (*orig_svc_refresh_baa)(id, SEL, void (^)(NSError *));
static void
hook_svc_refresh_baa(id self, SEL _cmd, void (^completion)(NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            cb(nil);
        });
        return;
    }
    void (*fn)(id, SEL, void (^)(NSError *)) = __atomic_load_n(&orig_svc_refresh_baa, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, completion);
    }
}

static void (*orig_svc_legacy_dev)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_legacy_dev(id self, SEL _cmd, id dsid, id device, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_svc_legacy_dev, __ATOMIC_ACQUIRE);
            if (fn != NULL) {
                fn(self, _cmd, dsid, device, cb);
            } else {
                cb(nil, nil);
            }
        });
        return;
    }
    void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) =
        __atomic_load_n(&orig_svc_legacy_dev, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, dsid, device, completion);
    }
}

static void (*orig_svc_legacy_ctx)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_legacy_ctx(id self, SEL _cmd, id ctx, id dsid, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_svc_legacy_ctx, __ATOMIC_ACQUIRE);
            if (fn != NULL) {
                fn(self, _cmd, ctx, dsid, cb);
            } else {
                cb(nil, nil);
            }
        });
        return;
    }
    void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) =
        __atomic_load_n(&orig_svc_legacy_ctx, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, ctx, dsid, completion);
    }
}

static void (*orig_svc_att_req)(id, SEL, id, void (^)(id, NSError *));
static void
hook_svc_att_req(id self, SEL _cmd, id reqData, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_baa_attestation_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, id, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_svc_att_req, __ATOMIC_ACQUIRE);
            if (fn != NULL) {
                fn(self, _cmd, reqData, cb);
            } else {
                cb(nil, nil);
            }
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(id, NSError *)) =
        __atomic_load_n(&orig_svc_att_req, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, reqData, completion);
    }
}

static void (*orig_svc_att_dev)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_att_dev(id self, SEL _cmd, id device, id req, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_attestation_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_svc_att_dev, __ATOMIC_ACQUIRE);
            if (fn != NULL) {
                fn(self, _cmd, device, req, cb);
            } else {
                cb(nil, nil);
            }
        });
        return;
    }
    void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) =
        __atomic_load_n(&orig_svc_att_dev, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, device, req, completion);
    }
}

/* --- AKAnisetteProvisioningController client hooks --- */

static id (*orig_apc_data_err)(id, SEL, NSError *__autoreleasing *);
static id
hook_apc_data_err(id self, SEL _cmd, NSError *__autoreleasing *error)
{
    char url[256];
    if (unixnu_read_anisette_url(url, sizeof(url))) {
        id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
        if (data != nil) {
            if (error != NULL) *error = nil;
            return data;
        }
    }
    id (*fn)(id, SEL, NSError *__autoreleasing *) = __atomic_load_n(&orig_apc_data_err, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd, error) : nil;
}

static void (*orig_apc_data_comp)(id, SEL, void (^)(id, NSError *));
static void
hook_apc_data_comp(id self, SEL _cmd, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_data_comp, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, cb);
            else cb(nil, nil);
        });
        return;
    }
    void (*fn)(id, SEL, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_data_comp, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, completion);
}

static id (*orig_apc_req_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_apc_req_err(id self, SEL _cmd, id req, NSError *__autoreleasing *error)
{
    char url[256];
    if (unixnu_read_anisette_url(url, sizeof(url))) {
        id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
        if (data != nil) {
            if (error != NULL) *error = nil;
            return data;
        }
    }
    id (*fn)(id, SEL, id, NSError *__autoreleasing *) = __atomic_load_n(&orig_apc_req_err, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd, req, error) : nil;
}

static void (*orig_apc_req_comp)(id, SEL, id, void (^)(id, NSError *));
static void
hook_apc_req_comp(id self, SEL _cmd, id req, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_req_comp, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, req, cb);
            else cb(nil, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_req_comp, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, req, completion);
}

static id (*orig_apc_fetch_err)(id, SEL, BOOL, NSError *__autoreleasing *);
static id
hook_apc_fetch_err(id self, SEL _cmd, BOOL prov, NSError *__autoreleasing *error)
{
    char url[256];
    if (unixnu_read_anisette_url(url, sizeof(url))) {
        id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
        if (data != nil) {
            if (error != NULL) *error = nil;
            return data;
        }
    }
    id (*fn)(id, SEL, BOOL, NSError *__autoreleasing *) = __atomic_load_n(&orig_apc_fetch_err, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd, prov, error) : nil;
}

static void (*orig_apc_fetch_comp)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_apc_fetch_comp(id self, SEL _cmd, BOOL prov, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_apc_fetch_comp, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, prov, cb);
            else cb(nil, nil);
        });
        return;
    }
    void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_fetch_comp, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, prov, completion);
}

static void (*orig_apc_set_time_adj)(id, SEL, id, void (^)(NSError *));
static void
hook_apc_set_time_adj(id self, SEL _cmd, id serverTime, void (^completion)(NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            cb(nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(NSError *)) = __atomic_load_n(&orig_apc_set_time_adj, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, serverTime, completion);
}

static id (*orig_apc_ifetch_err)(id, SEL, BOOL, NSError *__autoreleasing *);
static id
hook_apc_ifetch_err(id self, SEL _cmd, BOOL prov, NSError *__autoreleasing *error)
{
    char url[256];
    if (unixnu_read_anisette_url(url, sizeof(url))) {
        id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
        if (data != nil) {
            if (error != NULL) *error = nil;
            return data;
        }
    }
    id (*fn)(id, SEL, BOOL, NSError *__autoreleasing *) =
        __atomic_load_n(&orig_apc_ifetch_err, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd, prov, error) : nil;
}

static void (*orig_apc_ifetch_comp)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_apc_ifetch_comp(id self, SEL _cmd, BOOL prov, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_apc_ifetch_comp, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, prov, cb);
            else cb(nil, nil);
        });
        return;
    }
    void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) =
        __atomic_load_n(&orig_apc_ifetch_comp, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, prov, completion);
}

static void (*orig_apc_legacy_comp)(id, SEL, id, void (^)(id, NSError *));
static void
hook_apc_legacy_comp(id self, SEL _cmd, id dsid, void (^completion)(id, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(id, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id data = unixnu_build_ak_anisette_data(unixnu_fetch_anisette_headers());
            if (data != nil) {
                cb(data, nil);
                return;
            }
            void (*fn)(id, SEL, id, void (^)(id, NSError *)) =
                __atomic_load_n(&orig_apc_legacy_comp, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, dsid, cb);
            else cb(nil, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(id, NSError *)) =
        __atomic_load_n(&orig_apc_legacy_comp, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, dsid, completion);
}

static void (*orig_apc_sync_comp)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_apc_sync_comp(id self, SEL _cmd, id simData, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(BOOL, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_fetch_anisette_headers() != nil) {
                cb(YES, nil);
                return;
            }
            void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) =
                __atomic_load_n(&orig_apc_sync_comp, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, simData, cb);
            else cb(NO, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) =
        __atomic_load_n(&orig_apc_sync_comp, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, simData, completion);
}

static void (*orig_apc_erase_comp)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_apc_erase_comp(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(BOOL, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_reprovision_anisette()) {
                cb(YES, nil);
                return;
            }
            void (*fn)(id, SEL, void (^)(BOOL, NSError *)) =
                __atomic_load_n(&orig_apc_erase_comp, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, cb);
            else cb(NO, nil);
        });
        return;
    }
    void (*fn)(id, SEL, void (^)(BOOL, NSError *)) =
        __atomic_load_n(&orig_apc_erase_comp, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, completion);
}

static void (*orig_apc_reset_id)(id, SEL, void (^)(NSError *));
static void
hook_apc_reset_id(id self, SEL _cmd, void (^completion)(NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            (void)unixnu_reprovision_anisette();
            if (cb != nil) cb(nil);
        });
        return;
    }
    void (*fn)(id, SEL, void (^)(NSError *)) = __atomic_load_n(&orig_apc_reset_id, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, completion);
}

static void (*orig_apc_refresh_baa)(id, SEL, void (^)(NSError *));
static void
hook_apc_refresh_baa(id self, SEL _cmd, void (^completion)(NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            cb(nil);
        });
        return;
    }
    void (*fn)(id, SEL, void (^)(NSError *)) = __atomic_load_n(&orig_apc_refresh_baa, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, completion);
}

static void (*orig_apc_prov_comp)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_apc_prov_comp(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(BOOL, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (unixnu_fetch_anisette_headers() != nil) {
                cb(YES, nil);
                return;
            }
            void (*fn)(id, SEL, void (^)(BOOL, NSError *)) =
                __atomic_load_n(&orig_apc_prov_comp, __ATOMIC_ACQUIRE);
            if (fn != NULL) fn(self, _cmd, cb);
            else cb(NO, nil);
        });
        return;
    }
    void (*fn)(id, SEL, void (^)(BOOL, NSError *)) =
        __atomic_load_n(&orig_apc_prov_comp, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, completion);
}

/* --- AKAppleIDPushHelperService (akd APNs fast-nil, cmd=100 guard, optional token file) --- */

static NSData *(*orig_ak_public_aps_token)(id, SEL);
static _Thread_local int t_in_ak_aps_probe = 0;

static NSData *
hook_ak_public_aps_token(id self, SEL _cmd)
{
    NSData *(*fn)(id, SEL) = __atomic_load_n(&orig_ak_public_aps_token, __ATOMIC_ACQUIRE);
    if (g_disabled || t_in_ak_aps_probe > 0 || self == nil) {
        return fn != NULL ? fn(self, _cmd) : nil;
    }
    Class cls = object_getClass(self);
    Ivar q_ivar = cls != Nil ? class_getInstanceVariable(cls, "_pushServiceQueue") : NULL;
    Ivar conn_ivar = cls != Nil ? class_getInstanceVariable(cls, "_apsConnection") : NULL;
    if (q_ivar == NULL || conn_ivar == NULL || ivar_getOffset(q_ivar) <= 0 || ivar_getOffset(conn_ivar) <= 0) {
        return fn != NULL ? fn(self, _cmd) : nil;
    }
    id q_obj = object_getIvar(self, q_ivar);
    if (q_obj == nil) {
        return fn != NULL ? fn(self, _cmd) : nil;
    }
    dispatch_queue_t q = (dispatch_queue_t)q_obj;
    __block bool has_conn = false;
    __block bool has_tok = false;
    SEL pub_sel = sel_registerName("publicToken");

    t_in_ak_aps_probe++;
    const char *cur_lbl = dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL);
    const char *q_lbl = dispatch_queue_get_label(q);
    if (cur_lbl != NULL && q_lbl != NULL && q_lbl[0] != '\0' && strcmp(cur_lbl, q_lbl) == 0) {
        id conn = object_getIvar(self, conn_ivar);
        has_conn = (conn != nil);
        if (conn != nil && [conn respondsToSelector:pub_sel]) {
            NSData *tok = ((NSData *(*)(id, SEL))objc_msgSend)(conn, pub_sel);
            has_tok = (tok != nil);
        }
    } else {
        dispatch_sync(q, ^{
            id conn = object_getIvar(self, conn_ivar);
            has_conn = (conn != nil);
            if (conn != nil && [conn respondsToSelector:pub_sel]) {
                NSData *tok = ((NSData *(*)(id, SEL))objc_msgSend)(conn, pub_sel);
                has_tok = (tok != nil);
            }
        });
    }
    t_in_ak_aps_probe--;

    if (has_conn && !has_tok) {
        unixnu_log("unixnu_ios_auth[akd]: _publicAPSToken fast-nil (skip 30s wait while apsd connects)\n");
        return nil;
    }
    return fn != NULL ? fn(self, _cmd) : nil;
}

static BOOL (*orig_ak_should_process_push)(id, SEL, id, id);
static BOOL
hook_ak_should_process_push(id self, SEL _cmd, id message, id account)
{
    if (g_is_akd && !g_disabled && message != nil) {
        SEL cmd_sel = sel_registerName("command");
        if ([message respondsToSelector:cmd_sel]) {
            NSUInteger cmd = ((NSUInteger (*)(id, SEL))objc_msgSend)(message, cmd_sel);
            /* Suppress ONLY command 100 (AKPushMessageCommandShowLoginCode) which calls non-SEP adid. */
            if (cmd == 100u) {
                unixnu_log("unixnu_ios_auth[akd]: suppress 2FA login-code push cmd=100\n");
                return NO;
            }
        }
    }
    BOOL (*fn)(id, SEL, id, id) = __atomic_load_n(&orig_ak_should_process_push, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd, message, account) : NO;
}

static pthread_mutex_t g_apns_tok_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_apns_tok_checked_ms = 0LL;
static char g_apns_tok_cached[UNIXNU_AUTH_APNS_TOKEN_MAX_HEX + 1u] = "";

static bool
unixnu_parse_hex_token(const char *raw, char *out, size_t cap)
{
    if (out != NULL && cap > 0u) out[0] = '\0';
    if (raw == NULL || out == NULL || cap <= UNIXNU_AUTH_APNS_TOKEN_MAX_HEX) return false;
    while (*raw == ' ' || *raw == '\t' || *raw == '\r' || *raw == '\n') raw++;
    size_t len = 0u;
    while (raw[len] != '\0' && raw[len] != '\r' && raw[len] != '\n' && raw[len] != ' ' && raw[len] != '\t') {
        char c = raw[len];
        bool is_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!is_hex || len >= UNIXNU_AUTH_APNS_TOKEN_MAX_HEX) {
            return false;
        }
        out[len++] = c;
    }
    if (len < UNIXNU_AUTH_APNS_TOKEN_MIN_HEX || (len & 1u) != 0u) {
        out[0] = '\0';
        return false;
    }
    out[len] = '\0';
    return true;
}

static bool
unixnu_read_apns_token_file(char *out, size_t cap)
{
    int64_t now = unixnu_monotonic_ms();
    pthread_mutex_lock(&g_apns_tok_mu);
    if (g_apns_tok_checked_ms != 0LL && (now - g_apns_tok_checked_ms) < UNIXNU_AUTH_RETRY_TTL_MS) {
        bool ok = (g_apns_tok_cached[0] != '\0');
        if (ok && out != NULL && cap > 0u) strlcpy(out, g_apns_tok_cached, cap);
        pthread_mutex_unlock(&g_apns_tok_mu);
        return ok;
    }
    pthread_mutex_unlock(&g_apns_tok_mu);

    char tok[UNIXNU_AUTH_APNS_TOKEN_MAX_HEX + 1u];
    tok[0] = '\0';
    int fd = unixnu_open_retry(UNIXNU_AUTH_APNS_TOKEN_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= (off_t)UNIXNU_AUTH_APNS_TOKEN_MIN_HEX &&
            st.st_size <= 256) {
            char raw[257];
            ssize_t n = read(fd, raw, 256);
            if (n > 0) {
                raw[n] = '\0';
                (void)unixnu_parse_hex_token(raw, tok, sizeof(tok));
            }
        }
        close(fd);
    }

    pthread_mutex_lock(&g_apns_tok_mu);
    strlcpy(g_apns_tok_cached, tok, sizeof(g_apns_tok_cached));
    g_apns_tok_checked_ms = now;
    bool ok = (g_apns_tok_cached[0] != '\0');
    if (ok && out != NULL && cap > 0u) strlcpy(out, g_apns_tok_cached, cap);
    pthread_mutex_unlock(&g_apns_tok_mu);
    return ok;
}

static NSString *(*orig_ak_public_aps_token_string)(id, SEL);
static NSString *
hook_ak_public_aps_token_string(id self, SEL _cmd)
{
    if (!g_disabled) {
        char tok[UNIXNU_AUTH_APNS_TOKEN_MAX_HEX + 1u];
        if (unixnu_read_apns_token_file(tok, sizeof(tok))) {
            NSString *nsTok = [NSString stringWithUTF8String:tok];
            if (nsTok.length >= UNIXNU_AUTH_APNS_TOKEN_MIN_HEX) {
                return nsTok;
            }
        }
    }
    NSString *(*fn)(id, SEL) = __atomic_load_n(&orig_ak_public_aps_token_string, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd) : nil;
}

/* --- AIASSession GSA 4-tuple & Request.cpd alignment (akd only) --- */

static id (*orig_aias_req_with_url)(id, SEL, id, id, id, id, id, id, id, id);
static _Thread_local int t_in_aias_hook = 0;

static id
hook_aias_request_with_url(id self, SEL _cmd, id url, id data, id clientInfo,
                           id proxiedClientInfo, id companionClientInfo,
                           id teamId, id clientId, id additionalHeaders)
{
    id (*fn)(id, SEL, id, id, id, id, id, id, id, id) =
        __atomic_load_n(&orig_aias_req_with_url, __ATOMIC_ACQUIRE);
    id effData = data;
    id effClientInfo = clientInfo;
    id effAddHdrs = additionalHeaders;

    if (t_in_aias_hook == 0 && g_is_akd && !g_disabled &&
        [url isKindOfClass:[NSURL class]] && unixnu_is_gsa_url((NSURL *)url)) {
        t_in_aias_hook++;
        NSDictionary *hdrs = unixnu_fetch_anisette_headers();
        NSString *gsaCi = hdrs[@"X-UniXNU-GSA-Client-Info"] ?: hdrs[@"X-MMe-Client-Info"];
        NSString *gsaDevId = hdrs[@"X-UniXNU-GSA-Device-Id"] ?: hdrs[@"X-Mme-Device-Id"];
        if ([gsaCi isKindOfClass:[NSString class]] && gsaCi.length > 0 &&
            [gsaDevId isKindOfClass:[NSString class]] && gsaDevId.length > 0) {
            effClientInfo = gsaCi;
            NSMutableDictionary *mHdrs = [additionalHeaders isKindOfClass:[NSDictionary class]]
                ? [(NSDictionary *)additionalHeaders mutableCopy]
                : [NSMutableDictionary dictionaryWithCapacity:8];
            unixnu_dict_set_ci(mHdrs, @"X-MMe-Client-Info", gsaCi);
            unixnu_dict_set_ci(mHdrs, @"X-Mme-Device-Id", gsaDevId);
            if (mHdrs[@"X-Apple-I-Provisioning-Device-Id"] != nil) {
                unixnu_dict_set_ci(mHdrs, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
            }
            static NSString *const kAniKeys[] = {
                @"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU",
            };
            for (size_t i = 0; i < sizeof(kAniKeys) / sizeof(kAniKeys[0]); i++) {
                id v = hdrs[kAniKeys[i]];
                if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
                    unixnu_dict_set_ci(mHdrs, kAniKeys[i], v);
                }
            }
            effAddHdrs = [mHdrs copy];

            if ([data isKindOfClass:[NSDictionary class]]) {
                NSDictionary *dataDict = (NSDictionary *)data;
                id cpdObj = dataDict[@"cpd"];
                if ([cpdObj isKindOfClass:[NSDictionary class]]) {
                    NSMutableDictionary *mData = [dataDict mutableCopy];
                    NSMutableDictionary *mCpd = [(NSDictionary *)cpdObj mutableCopy];
                    unixnu_dict_set_ci(mCpd, @"X-Mme-Device-Id", gsaDevId);
                    if (mCpd[@"X-MMe-Client-Info"] != nil) {
                        unixnu_dict_set_ci(mCpd, @"X-MMe-Client-Info", gsaCi);
                    }
                    if (mCpd[@"X-Apple-I-Provisioning-Device-Id"] != nil) {
                        unixnu_dict_set_ci(mCpd, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
                    }
                    for (size_t i = 0; i < sizeof(kAniKeys) / sizeof(kAniKeys[0]); i++) {
                        NSString *k = kAniKeys[i];
                        id v = hdrs[k];
                        if (![v isKindOfClass:[NSString class]] || [(NSString *)v length] == 0) {
                            continue;
                        }
                        if ([k isEqualToString:@"X-Apple-I-MD-RINFO"] && [mCpd[k] isKindOfClass:[NSNumber class]]) {
                            uint64_t rv = rw_anisette_parse_rinfo([(NSString *)v UTF8String]);
                            unixnu_dict_set_ci(mCpd, k, @(rv));
                        } else {
                            unixnu_dict_set_ci(mCpd, k, v);
                        }
                    }
                    mData[@"cpd"] = [mCpd copy];
                    effData = [mData copy];
                }
            }
        }
        t_in_aias_hook--;
    }

    return fn != NULL
        ? fn(self, _cmd, url, effData, effClientInfo, proxiedClientInfo,
             companionClientInfo, teamId, clientId, effAddHdrs)
        : nil;
}

/* --- AuthKit & AppleAccount Request Alignment --- */

static void (*orig_ak_sign_request)(id, SEL, NSMutableURLRequest *);
static void
hook_ak_sign_request(id self, SEL _cmd, NSMutableURLRequest *req)
{
    void (*fn)(id, SEL, NSMutableURLRequest *) = __atomic_load_n(&orig_ak_sign_request, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, req);
    }
    unixnu_apply_gsa_identity_to_request(req, true);
}

static void (*orig_ak_add_ani_hdrs)(id, SEL);
static void
hook_ak_add_ani_hdrs(id self, SEL _cmd)
{
    if (unixnu_read_anisette_url(NULL, 0) && [self isKindOfClass:[NSMutableURLRequest class]]) {
        NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
        NSString *reqUrlStr = mreq.URL.absoluteString;
        if (reqUrlStr != nil && unixnu_request_wants_aligned_identity(mreq.URL)) {
            NSDictionary *hdrs = unixnu_fetch_anisette_headers();
            if (hdrs != nil) {
                for (NSString *key in hdrs) {
                    if (![key isKindOfClass:[NSString class]] || unixnu_hdr_is_internal_key(key)) {
                        continue;
                    }
                    id value = hdrs[key];
                    if ([value isKindOfClass:[NSString class]] && [(NSString *)value length] > 0) {
                        [mreq setValue:(NSString *)value forHTTPHeaderField:key];
                    }
                }
                unixnu_apply_gsa_identity_to_request(mreq, true);
                return;
            }
        }
    }
    void (*fn)(id, SEL) = __atomic_load_n(&orig_ak_add_ani_hdrs, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd);
    if ([self isKindOfClass:[NSMutableURLRequest class]]) {
        unixnu_apply_gsa_identity_to_request((NSMutableURLRequest *)self, true);
    }
}

static void (*orig_ak_add_attest_hdrs)(id, SEL);
static void
hook_ak_add_attest_hdrs(id self, SEL _cmd)
{
    void (*fn)(id, SEL) = __atomic_load_n(&orig_ak_add_attest_hdrs, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd);
    if (unixnu_read_anisette_url(NULL, 0) && [self isKindOfClass:[NSMutableURLRequest class]]) {
        NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
        if (mreq.URL != nil && unixnu_request_wants_aligned_identity(mreq.URL)) {
            NSDictionary *hdrs = unixnu_fetch_anisette_headers();
            if (hdrs != nil) {
                static NSString *const kAttAniKeys[] = {
                    @"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU",
                };
                for (size_t i = 0; i < sizeof(kAttAniKeys) / sizeof(kAttAniKeys[0]); i++) {
                    id value = hdrs[kAttAniKeys[i]];
                    if ([value isKindOfClass:[NSString class]] && [(NSString *)value length] > 0) {
                        [mreq setValue:(NSString *)value forHTTPHeaderField:kAttAniKeys[i]];
                    }
                }
                unixnu_apply_gsa_identity_to_request(mreq, true);
            }
        }
    }
}

static void (*orig_ak_add_client_info_hdr)(id, SEL);
static void
hook_ak_add_client_info_hdr(id self, SEL _cmd)
{
    void (*fn)(id, SEL) = __atomic_load_n(&orig_ak_add_client_info_hdr, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd);
    if ([self isKindOfClass:[NSMutableURLRequest class]]) {
        unixnu_apply_gsa_identity_to_request((NSMutableURLRequest *)self, false);
    }
}

static void (*orig_ak_add_dev_udid_hdr)(id, SEL);
static void
hook_ak_add_dev_udid_hdr(id self, SEL _cmd)
{
    void (*fn)(id, SEL) = __atomic_load_n(&orig_ak_add_dev_udid_hdr, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd);
    if ([self isKindOfClass:[NSMutableURLRequest class]]) {
        unixnu_apply_gsa_identity_to_request((NSMutableURLRequest *)self, false);
    }
}

static void (*orig_ak_add_prov_udid_hdr)(id, SEL);
static void
hook_ak_add_prov_udid_hdr(id self, SEL _cmd)
{
    void (*fn)(id, SEL) = __atomic_load_n(&orig_ak_add_prov_udid_hdr, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd);
    if ([self isKindOfClass:[NSMutableURLRequest class]]) {
        unixnu_apply_gsa_identity_to_request((NSMutableURLRequest *)self, false);
    }
}

static void (*orig_aa_add_devid_hdr)(id, SEL);
static void
hook_aa_add_devid_hdr(id self, SEL _cmd)
{
    void (*fn)(id, SEL) = __atomic_load_n(&orig_aa_add_devid_hdr, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd);
    if ([self isKindOfClass:[NSMutableURLRequest class]]) {
        unixnu_apply_gsa_identity_to_request((NSMutableURLRequest *)self, false);
    }
}

static NSDictionary *(*orig_aa_dev_prov_info)(id, SEL);
static NSDictionary *
hook_aa_dev_prov_info(id self, SEL _cmd)
{
    char url[256];
    if (unixnu_read_anisette_url(url, sizeof(url))) {
        NSDictionary *hdrs = unixnu_fetch_anisette_headers();
        NSString *mid = [hdrs[@"X-Apple-I-MD-M"] isKindOfClass:[NSString class]] ? hdrs[@"X-Apple-I-MD-M"] : nil;
        NSString *otp = [hdrs[@"X-Apple-I-MD"] isKindOfClass:[NSString class]] ? hdrs[@"X-Apple-I-MD"] : nil;
        if (mid.length > 0 && otp.length > 0) {
            return @{ @"mid_data" : mid, @"otp_data" : otp };
        }
    }
    NSDictionary *(*fn)(id, SEL) = __atomic_load_n(&orig_aa_dev_prov_info, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd) : nil;
}

static void (*orig_aa_absinthe_flow)(id, SEL, id, id, void (^)(NSDictionary *, NSError *));
static void
hook_aa_absinthe_flow(id self, SEL _cmd, id data, id flowID, void (^completion)(NSDictionary *, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(NSDictionary *, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            cb(nil, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, id, void (^)(NSDictionary *, NSError *)) =
        __atomic_load_n(&orig_aa_absinthe_flow, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, data, flowID, completion);
}

static void (*orig_aa_absinthe_noflow)(id, SEL, id, void (^)(NSDictionary *, NSError *));
static void
hook_aa_absinthe_noflow(id self, SEL _cmd, id data, void (^completion)(NSDictionary *, NSError *))
{
    char url[256];
    if (completion != nil && unixnu_read_anisette_url(url, sizeof(url))) {
        void (^cb)(NSDictionary *, NSError *) = [completion copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            cb(nil, nil);
        });
        return;
    }
    void (*fn)(id, SEL, id, void (^)(NSDictionary *, NSError *)) =
        __atomic_load_n(&orig_aa_absinthe_noflow, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, data, completion);
}

static id
unixnu_align_aa_url_request_obj(id reqObj, bool include_aa_md)
{
    if (reqObj == nil || ![reqObj isKindOfClass:[NSURLRequest class]]) {
        return reqObj;
    }
    NSURL *url = ((NSURLRequest *)reqObj).URL;
    if (!unixnu_is_icloud_https_url(url)) {
        return reqObj;
    }
    NSMutableURLRequest *mreq = [reqObj isKindOfClass:[NSMutableURLRequest class]]
        ? (NSMutableURLRequest *)reqObj
        : [(NSURLRequest *)reqObj mutableCopy];
    if (mreq == nil) {
        return reqObj;
    }
    unixnu_apply_gsa_identity_to_request(mreq, false);
    if (include_aa_md) {
        NSDictionary *hdrs = unixnu_fetch_anisette_headers();
        NSString *mid = hdrs[@"X-Apple-I-MD-M"];
        NSString *otp = hdrs[@"X-Apple-I-MD"];
        if ([mid isKindOfClass:[NSString class]] && mid.length > 0 &&
            [otp isKindOfClass:[NSString class]] && otp.length > 0) {
            [mreq setValue:otp forHTTPHeaderField:@"X-Apple-MD"];
            [mreq setValue:mid forHTTPHeaderField:@"X-Apple-MD-M"];
        }
    }
    return mreq;
}

static id (*orig_aa_base_req)(id, SEL);
static id
hook_aa_base_req(id self, SEL _cmd)
{
    id (*fn)(id, SEL) = __atomic_load_n(&orig_aa_base_req, __ATOMIC_ACQUIRE);
    id reqObj = fn != NULL ? fn(self, _cmd) : nil;
    return unixnu_align_aa_url_request_obj(reqObj, false);
}

static id (*orig_aa_login_delegates_req)(id, SEL);
static id
hook_aa_login_delegates_req(id self, SEL _cmd)
{
    id (*fn)(id, SEL) = __atomic_load_n(&orig_aa_login_delegates_req, __ATOMIC_ACQUIRE);
    id reqObj = fn != NULL ? fn(self, _cmd) : nil;
    return unixnu_align_aa_url_request_obj(reqObj, true);
}

static id (*orig_aa_login_acct_req)(id, SEL);
static id
hook_aa_login_acct_req(id self, SEL _cmd)
{
    id (*fn)(id, SEL) = __atomic_load_n(&orig_aa_login_acct_req, __ATOMIC_ACQUIRE);
    id reqObj = fn != NULL ? fn(self, _cmd) : nil;
    return unixnu_align_aa_url_request_obj(reqObj, true);
}

static void (*orig_aa_ctx_appleid_hdrs)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *));
static void
hook_aa_ctx_appleid_hdrs(id self, SEL _cmd, id session, id task, id response,
                         void (^completionHandler)(BOOL, NSDictionary *))
{
    void (*fn)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *)) =
        __atomic_load_n(&orig_aa_ctx_appleid_hdrs, __ATOMIC_ACQUIRE);
    if (fn == NULL) {
        if (completionHandler != nil) completionHandler(NO, nil);
        return;
    }
    NSURL *taskUrl = nil;
    if (completionHandler != nil && task != nil && !g_disabled) {
        id req = nil;
        if ([task respondsToSelector:@selector(currentRequest)]) {
            req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(currentRequest));
        }
        if (req == nil && [task respondsToSelector:@selector(originalRequest)]) {
            req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(originalRequest));
        }
        if ([req isKindOfClass:[NSURLRequest class]]) {
            taskUrl = ((NSURLRequest *)req).URL;
        }
    }
    if (!unixnu_is_icloud_https_url(taskUrl)) {
        fn(self, _cmd, session, task, response, completionHandler);
        return;
    }
    void (^cb)(BOOL, NSDictionary *) = [completionHandler copy];
    fn(self, _cmd, session, task, response, ^(BOOL shouldRetry, NSDictionary *hdrsIn) {
        if (shouldRetry) {
            NSDictionary *ani = unixnu_fetch_anisette_headers();
            NSString *gsaCi = ani[@"X-UniXNU-GSA-Client-Info"] ?: ani[@"X-MMe-Client-Info"];
            NSString *gsaDevId = ani[@"X-UniXNU-GSA-Device-Id"] ?: ani[@"X-Mme-Device-Id"];
            NSString *gsaLu = ani[@"X-Apple-I-MD-LU"];
            if ([gsaCi isKindOfClass:[NSString class]] && gsaCi.length > 0 &&
                [gsaDevId isKindOfClass:[NSString class]] && gsaDevId.length > 0) {
                NSMutableDictionary *m = [hdrsIn isKindOfClass:[NSDictionary class]]
                    ? [hdrsIn mutableCopy]
                    : [NSMutableDictionary dictionaryWithCapacity:8];
                unixnu_dict_set_ci(m, @"X-MMe-Client-Info", gsaCi);
                unixnu_dict_set_ci(m, @"X-Mme-Device-Id", gsaDevId);
                unixnu_dict_set_ci(m, @"Device-UDID", gsaDevId);
                unixnu_dict_set_ci(m, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
                unixnu_dict_set_ci(m, @"X-Apple-Device-Id", gsaDevId);
                if ([gsaLu isKindOfClass:[NSString class]] && gsaLu.length > 0) {
                    unixnu_dict_set_ci(m, @"X-Apple-I-MD-LU", gsaLu);
                }
                cb(shouldRetry, [m copy]);
                return;
            }
        }
        cb(shouldRetry, hdrsIn);
    });
}

static void
install_auth_hooks(void)
{
    /* AKNativeAnisetteService */
    (void)unixnu_swizzle_method("AKNativeAnisetteService",
                                "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",
                                false, (IMP)hook_nat_fetch_anisette, (IMP *)&orig_nat_fetch_anisette);
    (void)unixnu_swizzle_method("AKNativeAnisetteService", "provisionAnisetteWithCompletion:",
                                false, (IMP)hook_nat_prov, (IMP *)&orig_nat_prov);
    (void)unixnu_swizzle_method("AKNativeAnisetteService", "syncAnisetteWithSIMData:completion:",
                                false, (IMP)hook_nat_sync, (IMP *)&orig_nat_sync);
    (void)unixnu_swizzle_method("AKNativeAnisetteService", "eraseAnisetteWithCompletion:",
                                false, (IMP)hook_nat_erase, (IMP *)&orig_nat_erase);
    (void)unixnu_swizzle_method("AKNativeAnisetteService", "legacyAnisetteDataForDSID:withCompletion:",
                                false, (IMP)hook_nat_legacy, (IMP *)&orig_nat_legacy);
    (void)unixnu_swizzle_method("AKNativeAnisetteService", "fetchAttestationDataForRequestData:completion:",
                                false, (IMP)hook_nat_att_req, (IMP *)&orig_nat_att_req);
    (void)unixnu_swizzle_method("AKNativeAnisetteService", "_isProcessExemptedFromVMBAA",
                                false, (IMP)hook_nat_vm_baa_exempt, (IMP *)&orig_nat_vm_baa_exempt);

    /* BAA exemption */
    (void)unixnu_swizzle_method("AKDevice", "isStrongDeviceIdentitySupported",
                                false, (IMP)hook_ak_device_strong_id, (IMP *)&orig_ak_device_strong_id);
    (void)unixnu_swizzle_method("AKStrongDeviceIdentitySigner",
                                "_shouldExcludeBAAForProcessName:requestHostName:completion:",
                                false, (IMP)hook_ak_should_exclude_baa, (IMP *)&orig_ak_should_exclude_baa);
    if (unixnu_baa_should_exclude()) {
        (void)unixnu_swizzle_method("AKBAAAttestationData", "updateFromAnisetteData:",
                                    false, (IMP)hook_baa_update_from_anisette,
                                    (IMP *)&orig_baa_update_from_anisette);
        (void)unixnu_swizzle_method("AKBAAAttestationData", "encodeWithCoder:",
                                    false, (IMP)hook_baa_encode_with_coder,
                                    (IMP *)&orig_baa_encode_with_coder);
        (void)unixnu_swizzle_method("AKBAAAttestationData", "allHeaders",
                                    false, (IMP)hook_baa_all_headers, (IMP *)&orig_baa_all_headers);
    }

    /* AKAnisetteProvisioningService (akd XPC delegate) */
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "fetchAnisetteDataForContext:provisionIfNecessary:withCompletion:",
                                false, (IMP)hook_svc_fetch, (IMP *)&orig_svc_fetch);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "fetchAnisetteDataAndProvisionIfNecessary:device:completion:",
                                false, (IMP)hook_svc_fetch_dev, (IMP *)&orig_svc_fetch_dev);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "provisionAnisetteForContext:withCompletion:",
                                false, (IMP)hook_svc_prov_ctx, (IMP *)&orig_svc_prov_ctx);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "provisionAnisetteForDevice:completion:",
                                false, (IMP)hook_svc_prov_dev, (IMP *)&orig_svc_prov_dev);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "syncAnisetteForContext:withSIMData:completion:",
                                false, (IMP)hook_svc_sync_ctx, (IMP *)&orig_svc_sync_ctx);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "syncAnisetteWithSIMData:device:completion:",
                                false, (IMP)hook_svc_sync_dev, (IMP *)&orig_svc_sync_dev);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "eraseAnisetteForDevice:completion:",
                                false, (IMP)hook_svc_erase_dev, (IMP *)&orig_svc_erase_dev);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "resetDeviceIdentityWithCompletion:",
                                false, (IMP)hook_svc_reset_id, (IMP *)&orig_svc_reset_id);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "setTimeAdjustmentWithServerTime:completion:",
                                false, (IMP)hook_svc_set_time_adj, (IMP *)&orig_svc_set_time_adj);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "refreshBAADeviceTokenWithCompletion:",
                                false, (IMP)hook_svc_refresh_baa, (IMP *)&orig_svc_refresh_baa);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "legacyAnisetteDataForDSID:device:completion:",
                                false, (IMP)hook_svc_legacy_dev, (IMP *)&orig_svc_legacy_dev);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "legacyAnisetteDataForContext:DSID:withCompletion:",
                                false, (IMP)hook_svc_legacy_ctx, (IMP *)&orig_svc_legacy_ctx);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "attestationDataForRequestData:completion:",
                                false, (IMP)hook_svc_att_req, (IMP *)&orig_svc_att_req);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningService",
                                "attestationDataForDevice:withRequest:completion:",
                                false, (IMP)hook_svc_att_dev, (IMP *)&orig_svc_att_dev);

    /* AKAnisetteProvisioningController (client-side AuthKit) */
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController", "anisetteDataWithError:",
                                false, (IMP)hook_apc_data_err, (IMP *)&orig_apc_data_err);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController", "anisetteDataWithCompletion:",
                                false, (IMP)hook_apc_data_comp, (IMP *)&orig_apc_data_comp);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController", "anisetteDataForURLRequest:error:",
                                false, (IMP)hook_apc_req_err, (IMP *)&orig_apc_req_err);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController", "anisetteDataForURLRequest:completion:",
                                false, (IMP)hook_apc_req_comp, (IMP *)&orig_apc_req_comp);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController",
                                "fetchAnisetteDataAndProvisionIfNecessary:error:",
                                false, (IMP)hook_apc_fetch_err, (IMP *)&orig_apc_fetch_err);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController",
                                "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",
                                false, (IMP)hook_apc_fetch_comp, (IMP *)&orig_apc_fetch_comp);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController",
                                "_fetchAnisetteDataAndProvisionIfNecessary:error:",
                                false, (IMP)hook_apc_ifetch_err, (IMP *)&orig_apc_ifetch_err);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController",
                                "_fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",
                                false, (IMP)hook_apc_ifetch_comp, (IMP *)&orig_apc_ifetch_comp);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController",
                                "legacyAnisetteDataForDSID:withCompletion:",
                                false, (IMP)hook_apc_legacy_comp, (IMP *)&orig_apc_legacy_comp);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController", "syncWithSIMData:completion:",
                                false, (IMP)hook_apc_sync_comp, (IMP *)&orig_apc_sync_comp);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController", "eraseWithCompletion:",
                                false, (IMP)hook_apc_erase_comp, (IMP *)&orig_apc_erase_comp);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController", "resetDeviceIdentityWithCompletion:",
                                false, (IMP)hook_apc_reset_id, (IMP *)&orig_apc_reset_id);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController",
                                "setTimeAdjustmentWithServerTime:completion:",
                                false, (IMP)hook_apc_set_time_adj, (IMP *)&orig_apc_set_time_adj);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController",
                                "refreshBAADeviceTokenWithCompletion:",
                                false, (IMP)hook_apc_refresh_baa, (IMP *)&orig_apc_refresh_baa);
    (void)unixnu_swizzle_method("AKAnisetteProvisioningController", "provisionWithCompletion:",
                                false, (IMP)hook_apc_prov_comp, (IMP *)&orig_apc_prov_comp);

    /* AKAppleIDPushHelperService (APNs token fast-nil, cmd=100 guard, optional token file) */
    if (g_is_akd) {
        (void)unixnu_swizzle_method("AKAppleIDPushHelperService", "_publicAPSToken",
                                    false, (IMP)hook_ak_public_aps_token, (IMP *)&orig_ak_public_aps_token);
        (void)unixnu_swizzle_method("AKAppleIDPushHelperService", "_shouldProcessPushMessage:withAccount:",
                                    false, (IMP)hook_ak_should_process_push, (IMP *)&orig_ak_should_process_push);
        (void)unixnu_swizzle_method("AIASSession",
                                    "requestWithURL:data:clientInfo:proxiedClientInfo:companionClientInfo:"
                                    "appleITeamId:appleIClientId:additionalHeaders:",
                                    false, (IMP)hook_aias_request_with_url, (IMP *)&orig_aias_req_with_url);
    }
    (void)unixnu_swizzle_method("AKAppleIDPushHelperService", "publicAPSTokenString",
                                false, (IMP)hook_ak_public_aps_token_string,
                                (IMP *)&orig_ak_public_aps_token_string);

    /* AuthKit + AppleAccount request alignment (strictly GSA & *.icloud.com) */
    (void)unixnu_swizzle_method("AKAppleIDServerResourceLoadDelegate", "signRequest:",
                                false, (IMP)hook_ak_sign_request, (IMP *)&orig_ak_sign_request);
    (void)unixnu_swizzle_method("NSMutableURLRequest", "ak_addAnisetteHeaders",
                                false, (IMP)hook_ak_add_ani_hdrs, (IMP *)&orig_ak_add_ani_hdrs);
    (void)unixnu_swizzle_method("NSMutableURLRequest", "ak_addAttestationDataHeaders",
                                false, (IMP)hook_ak_add_attest_hdrs, (IMP *)&orig_ak_add_attest_hdrs);
    (void)unixnu_swizzle_method("NSMutableURLRequest", "ak_addClientInfoHeader",
                                false, (IMP)hook_ak_add_client_info_hdr, (IMP *)&orig_ak_add_client_info_hdr);
    (void)unixnu_swizzle_method("NSMutableURLRequest", "ak_addDeviceUDIDHeader",
                                false, (IMP)hook_ak_add_dev_udid_hdr, (IMP *)&orig_ak_add_dev_udid_hdr);
    (void)unixnu_swizzle_method("NSMutableURLRequest", "ak_addProvisioningUDIDHeader",
                                false, (IMP)hook_ak_add_prov_udid_hdr, (IMP *)&orig_ak_add_prov_udid_hdr);
    (void)unixnu_swizzle_method("NSMutableURLRequest", "aa_addDeviceIDHeader",
                                false, (IMP)hook_aa_add_devid_hdr, (IMP *)&orig_aa_add_devid_hdr);
    (void)unixnu_swizzle_method("AADeviceProvisioningSession", "deviceProvisioningInfo",
                                false, (IMP)hook_aa_dev_prov_info, (IMP *)&orig_aa_dev_prov_info);
    (void)unixnu_swizzle_method("AAURLSessionContext",
                                "_additionalAbsintheHeadersForData:withFlowID:completion:",
                                false, (IMP)hook_aa_absinthe_flow, (IMP *)&orig_aa_absinthe_flow);
    (void)unixnu_swizzle_method("AAURLSessionContext",
                                "_additionalAbsintheHeadersForData:completion:",
                                false, (IMP)hook_aa_absinthe_noflow, (IMP *)&orig_aa_absinthe_noflow);

    /* Upstream AMSAnisette V1/V1.5 and CoreADI leaves.  akd uses the AuthKit
     * selectors above; AppStore/AMS uses these class methods for Store and
     * per-DSID MD provisioning.  Both eventually reach the same offline
     * anisetted daemon. */
    if (!g_is_preferences && objc_getClass("AMSAnisette") != Nil) {
        int cnt = 0;
        cnt += unixnu_swizzle_method("AMSAnisette", "_headersForRequest:account:type:",
                                     true, (IMP)hook_ams_anisette_ihdrs,
                                     (IMP *)&orig_ams_anisette_ihdrs) ? 1 : 0;
        cnt += unixnu_swizzle_method("AMSAnisette", "_handleActionName:actionData:account:type:bag:",
                                     true, (IMP)hook_ams_ani_handle_action,
                                     (IMP *)&orig_ams_ani_handle_action) ? 1 : 0;
        cnt += unixnu_swizzle_method("AMSAnisette", "_eraseProvisioningForType:account:",
                                     true, (IMP)hook_ams_ani_erase,
                                     (IMP *)&orig_ams_ani_erase) ? 1 : 0;
        cnt += unixnu_swizzle_method("AMSAnisette", "_syncMachineWithActionData:type:account:bag:",
                                     true, (IMP)hook_ams_ani_sync,
                                     (IMP *)&orig_ams_ani_sync) ? 1 : 0;
        if (objc_getClass("AMSAnisetteProvisionTask") != Nil) {
            cnt += unixnu_swizzle_method("AMSAnisetteProvisionTask",
                                         "_startProvisioningWithOutputSessionID:error:",
                                         false, (IMP)hook_ams_prov_start,
                                         (IMP *)&orig_ams_prov_start) ? 1 : 0;
            cnt += unixnu_swizzle_method("AMSAnisetteProvisionTask",
                                         "_processFinishProvisioningResult:sessionID:error:",
                                         false, (IMP)hook_ams_prov_finish,
                                         (IMP *)&orig_ams_prov_finish) ? 1 : 0;
        }
        if (cnt > 0) {
            unixnu_boot_log("unixnu_ios_auth[%s]: AMSAnisette relay armed (%d)\n", g_proc, cnt);
        }
    }
    (void)unixnu_swizzle_method("AARequest", "urlRequest",
                                false, (IMP)hook_aa_base_req, (IMP *)&orig_aa_base_req);
    (void)unixnu_swizzle_method("AALoginDelegatesRequest", "urlRequest",
                                false, (IMP)hook_aa_login_delegates_req, (IMP *)&orig_aa_login_delegates_req);
    (void)unixnu_swizzle_method("AALoginAccountRequest", "urlRequest",
                                false, (IMP)hook_aa_login_acct_req, (IMP *)&orig_aa_login_acct_req);
    (void)unixnu_swizzle_method("AAURLSessionContext",
                                "URLSession:task:getAppleIDHeadersForResponse:completionHandler:",
                                false, (IMP)hook_aa_ctx_appleid_hdrs, (IMP *)&orig_aa_ctx_appleid_hdrs);
}

/* ============================================================================
 * Module 4: cdpd Non-SEP Interactive CDP/Octagon Guard (strictly cdpd)
 * ============================================================================ */

static bool
unixnu_cdpd_guard_enabled(void)
{
    if (g_disabled) {
        return false;
    }
    int fd = unixnu_open_retry(UNIXNU_AUTH_CDPD_GUARD_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return true;
    }
    char raw[16];
    ssize_t n = read(fd, raw, sizeof(raw) - 1u);
    close(fd);
    if (n <= 0) {
        return true;
    }
    raw[n] = '\0';
    return raw[0] != '0';
}

static void (*orig_cdpd_handle_state)(id, SEL, id, id, void (^)(BOOL, BOOL, NSError *));
static void
hook_cdpd_handle_state(id self, SEL _cmd, id ctx, id uiProvider, void (^completion)(BOOL, BOOL, NSError *))
{
    if (g_is_cdpd && uiProvider != nil && unixnu_cdpd_guard_enabled()) {
        if (completion != nil) {
            void (^cb)(BOOL, BOOL, NSError *) = [completion copy];
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                cb(YES, NO, nil);
            });
        }
        return;
    }
    void (*fn)(id, SEL, id, id, void (^)(BOOL, BOOL, NSError *)) =
        __atomic_load_n(&orig_cdpd_handle_state, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, ctx, uiProvider, completion);
}

static void (*orig_cdpd_repair_cdp)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_cdpd_repair_cdp(id self, SEL _cmd, id ctx, id uiProvider, void (^completion)(BOOL, NSError *))
{
    if (g_is_cdpd && uiProvider != nil && unixnu_cdpd_guard_enabled()) {
        if (completion != nil) {
            void (^cb)(BOOL, NSError *) = [completion copy];
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                cb(YES, nil);
            });
        }
        return;
    }
    void (*fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) =
        __atomic_load_n(&orig_cdpd_repair_cdp, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, ctx, uiProvider, completion);
}

static void (*orig_cdpd_repair_pdp)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_cdpd_repair_pdp(id self, SEL _cmd, id ctx, id uiProvider, void (^completion)(BOOL, NSError *))
{
    if (g_is_cdpd && uiProvider != nil && unixnu_cdpd_guard_enabled()) {
        if (completion != nil) {
            void (^cb)(BOOL, NSError *) = [completion copy];
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                cb(YES, nil);
            });
        }
        return;
    }
    void (*fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) =
        __atomic_load_n(&orig_cdpd_repair_pdp, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, ctx, uiProvider, completion);
}

static void (*orig_cdpd_should_repair)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_repair(id self, SEL _cmd, id ctx, BOOL forceFetch, void (^completion)(BOOL, NSError *))
{
    if (g_is_cdpd && unixnu_cdpd_guard_enabled()) {
        if (completion != nil) {
            void (^cb)(BOOL, NSError *) = [completion copy];
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                cb(NO, nil);
            });
        }
        return;
    }
    void (*fn)(id, SEL, id, BOOL, void (^)(BOOL, NSError *)) =
        __atomic_load_n(&orig_cdpd_should_repair, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, ctx, forceFetch, completion);
}

static void (*orig_cdpd_should_auth_repair)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_auth_repair(id self, SEL _cmd, id ctx, BOOL forceFetch, void (^completion)(BOOL, NSError *))
{
    if (g_is_cdpd && unixnu_cdpd_guard_enabled()) {
        if (completion != nil) {
            void (^cb)(BOOL, NSError *) = [completion copy];
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                cb(NO, nil);
            });
        }
        return;
    }
    void (*fn)(id, SEL, id, BOOL, void (^)(BOOL, NSError *)) =
        __atomic_load_n(&orig_cdpd_should_auth_repair, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, ctx, forceFetch, completion);
}

static void (*orig_cdpd_should_silent_escrow)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_silent_escrow(id self, SEL _cmd, id ctx, BOOL usingCache, void (^completion)(BOOL, NSError *))
{
    if (g_is_cdpd && unixnu_cdpd_guard_enabled()) {
        if (completion != nil) {
            void (^cb)(BOOL, NSError *) = [completion copy];
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                cb(NO, nil);
            });
        }
        return;
    }
    void (*fn)(id, SEL, id, BOOL, void (^)(BOOL, NSError *)) =
        __atomic_load_n(&orig_cdpd_should_silent_escrow, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, ctx, usingCache, completion);
}

static void (*orig_cdpd_post_followup)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_cdpd_post_followup(id self, SEL _cmd, id fctx, void (^completion)(BOOL, NSError *))
{
    if (g_is_cdpd && unixnu_cdpd_guard_enabled()) {
        if (completion != nil) {
            void (^cb)(BOOL, NSError *) = [completion copy];
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                cb(YES, nil);
            });
        }
        return;
    }
    void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) =
        __atomic_load_n(&orig_cdpd_post_followup, __ATOMIC_ACQUIRE);
    if (fn != NULL) fn(self, _cmd, fctx, completion);
}

static BOOL (*orig_cdpd_allow_enroll)(id, SEL);
static BOOL
hook_cdpd_allow_enroll(id self, SEL _cmd)
{
    if (g_is_cdpd && unixnu_cdpd_guard_enabled()) {
        return NO;
    }
    BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_cdpd_allow_enroll, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd) : NO;
}

static void
install_cdpd_hooks(void)
{
    (void)unixnu_swizzle_method("CDPDClientHandler",
                                "handleCloudDataProtectionStateWithContext:uiProvider:completion:",
                                false, (IMP)hook_cdpd_handle_state, (IMP *)&orig_cdpd_handle_state);
    (void)unixnu_swizzle_method("CDPDClientHandler",
                                "repairCloudDataProtectionStateWithContext:uiProvider:completion:",
                                false, (IMP)hook_cdpd_repair_cdp, (IMP *)&orig_cdpd_repair_cdp);
    (void)unixnu_swizzle_method("CDPDClientHandler",
                                "repairPDPStateWithContext:uiProvider:completion:",
                                false, (IMP)hook_cdpd_repair_pdp, (IMP *)&orig_cdpd_repair_pdp);
    (void)unixnu_swizzle_method("CDPDClientHandler",
                                "shouldPerformRepairForContext:forceFetch:completion:",
                                false, (IMP)hook_cdpd_should_repair, (IMP *)&orig_cdpd_should_repair);
    (void)unixnu_swizzle_method("CDPDClientHandler",
                                "shouldPerformAuthenticatedRepairForContext:forceFetch:completion:",
                                false, (IMP)hook_cdpd_should_auth_repair, (IMP *)&orig_cdpd_should_auth_repair);
    (void)unixnu_swizzle_method("CDPDClientHandler",
                                "shouldPerformSilentEscrowRecordRepairForContext:usingCache:completion:",
                                false, (IMP)hook_cdpd_should_silent_escrow, (IMP *)&orig_cdpd_should_silent_escrow);
    (void)unixnu_swizzle_method("CDPDClientHandler",
                                "postFollowUpWithContext:completion:",
                                false, (IMP)hook_cdpd_post_followup, (IMP *)&orig_cdpd_post_followup);
    (void)unixnu_swizzle_method("CDPDStateMachine", "shouldAllowEnrollment",
                                false, (IMP)hook_cdpd_allow_enroll, (IMP *)&orig_cdpd_allow_enroll);
}

/* ============================================================================
 * Module 5: cloudd Personal Persona, *.icloud.com C2 Alignment & HTTP/3 Guard
 * ============================================================================ */

static NSString *
unixnu_normalize_persona_id(NSString *val)
{
    if (val != nil && [val caseInsensitiveCompare:@UNIXNU_LEGACY_SYNTH_PERSONA] == NSOrderedSame) {
        return @UNIXNU_PERSONAL_PERSONA_FALLBACK;
    }
    return val;
}

static NSString *(*orig_ckpersona_identifier)(id, SEL);
static NSString *
hook_ckpersona_identifier(id self, SEL _cmd)
{
    NSString *(*fn)(id, SEL) = __atomic_load_n(&orig_ckpersona_identifier, __ATOMIC_ACQUIRE);
    NSString *val = fn != NULL ? fn(self, _cmd) : nil;
    return unixnu_normalize_persona_id(val);
}

static id (*orig_ckp_with_id_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_ckp_with_id_err(id self, SEL _cmd, id ident, NSError *__autoreleasing *err)
{
    id (*fn)(id, SEL, id, NSError *__autoreleasing *) = __atomic_load_n(&orig_ckp_with_id_err, __ATOMIC_ACQUIRE);
    id useIdent = [ident isKindOfClass:[NSString class]] ? unixnu_normalize_persona_id((NSString *)ident) : ident;
    return fn != NULL ? fn(self, _cmd, useIdent, err) : nil;
}

static id (*orig_um_attr_for_str)(id, SEL, id);
static id
hook_um_attr_for_str(id self, SEL _cmd, id ident)
{
    id (*fn)(id, SEL, id) = __atomic_load_n(&orig_um_attr_for_str, __ATOMIC_ACQUIRE);
    id useIdent = [ident isKindOfClass:[NSString class]] ? unixnu_normalize_persona_id((NSString *)ident) : ident;
    return fn != NULL ? fn(self, _cmd, useIdent) : nil;
}

static id (*orig_um_attr_for_str_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_um_attr_for_str_err(id self, SEL _cmd, id ident, NSError *__autoreleasing *err)
{
    id (*fn)(id, SEL, id, NSError *__autoreleasing *) =
        __atomic_load_n(&orig_um_attr_for_str_err, __ATOMIC_ACQUIRE);
    id useIdent = [ident isKindOfClass:[NSString class]] ? unixnu_normalize_persona_id((NSString *)ident) : ident;
    return fn != NULL ? fn(self, _cmd, useIdent, err) : nil;
}

static id (*orig_c2_copy_decorate_req)(id, SEL, id);
static id
hook_c2_copy_decorate_req(id self, SEL _cmd, id req)
{
    id (*fn)(id, SEL, id) = __atomic_load_n(&orig_c2_copy_decorate_req, __ATOMIC_ACQUIRE);
    id decorated = fn != NULL ? fn(self, _cmd, req) : nil;
    if (g_is_cloudd && !g_disabled && decorated != nil && [decorated isKindOfClass:[NSURLRequest class]]) {
        NSURLRequest *ureq = (NSURLRequest *)decorated;
        NSURL *url = ureq.URL;
        if (unixnu_is_icloud_https_url(url) && [decorated isKindOfClass:[NSMutableURLRequest class]]) {
            NSDictionary *ani = unixnu_fetch_anisette_headers();
            NSString *gsaCi = ani[@"X-UniXNU-GSA-Client-Info"] ?: ani[@"X-MMe-Client-Info"];
            NSString *gsaDevId = ani[@"X-UniXNU-GSA-Device-Id"] ?: ani[@"X-Mme-Device-Id"];
            if ([gsaCi isKindOfClass:[NSString class]] && gsaCi.length > 0 &&
                [gsaDevId isKindOfClass:[NSString class]] && gsaDevId.length > 0) {
                NSMutableURLRequest *mreq = (NSMutableURLRequest *)decorated;
                [mreq setValue:gsaCi forHTTPHeaderField:@"X-MMe-Client-Info"];
                if ([mreq valueForHTTPHeaderField:@"X-CloudKit-DeviceID"] != nil) {
                    [mreq setValue:gsaDevId forHTTPHeaderField:@"X-CloudKit-DeviceID"];
                }
                if ([mreq valueForHTTPHeaderField:@"X-Mme-Device-Id"] != nil) {
                    [mreq setValue:gsaDevId forHTTPHeaderField:@"X-Mme-Device-Id"];
                }
                if ([mreq valueForHTTPHeaderField:@"X-Apple-Device-Id"] != nil) {
                    [mreq setValue:gsaDevId forHTTPHeaderField:@"X-Apple-Device-Id"];
                }
            }
        }
        if (unixnu_is_icloud_content_url(url)) {
            SEL setH3 = sel_registerName("setAssumesHTTP3Capable:");
            if ([decorated respondsToSelector:setH3]) {
                ((void (*)(id, SEL, BOOL))objc_msgSend)(decorated, setH3, NO);
            }
        }
    }
    return decorated;
}

static void (*orig_c2_set_http3)(id, SEL, BOOL);
static void
hook_c2_set_http3(id self, SEL _cmd, BOOL enabled)
{
    void (*fn)(id, SEL, BOOL) = __atomic_load_n(&orig_c2_set_http3, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, (g_is_cloudd && !g_disabled) ? NO : enabled);
    }
}

static void
install_cloudd_hooks(void)
{
    (void)unixnu_swizzle_method("CKPersona", "identifier", false,
                                (IMP)hook_ckpersona_identifier, (IMP *)&orig_ckpersona_identifier);
    (void)unixnu_swizzle_method("CKPersona", "personaWithIdentifier:error:", true,
                                (IMP)hook_ckp_with_id_err, (IMP *)&orig_ckp_with_id_err);
    (void)unixnu_swizzle_method("UMUserPersonaAttributes", "personaAttributesForPersonaUniqueString:", true,
                                (IMP)hook_um_attr_for_str, (IMP *)&orig_um_attr_for_str);
    (void)unixnu_swizzle_method("UMUserPersonaAttributes",
                                "personaAttributesForPersonaUniqueString:withError:", true,
                                (IMP)hook_um_attr_for_str_err, (IMP *)&orig_um_attr_for_str_err);
    (void)unixnu_swizzle_method("C2RequestOptions", "copyAndDecorateRequest:", false,
                                (IMP)hook_c2_copy_decorate_req, (IMP *)&orig_c2_copy_decorate_req);
    (void)unixnu_swizzle_method("C2RequestOptions", "set_allowsHTTP3:", false,
                                (IMP)hook_c2_set_http3, (IMP *)&orig_c2_set_http3);
}

/* ============================================================================
 * Module 6: apsd Default-On BAA Opt-Out & Standalone PKCS#12 Client Identity
 * ============================================================================ */

static pthread_mutex_t g_apsd_mu = PTHREAD_MUTEX_INITIALIZER;
/* APNs identity failures were silent (verbose-gated log, discarded
 * swizzle results): a 0600 root-owned p12 staged for mobile-uid apsd
 * failed invisibly. Always log the apsd identity outcome. */
static void
unixnu_apsd_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}
static SecIdentityRef g_apsd_identity = NULL;
static int64_t g_apsd_last_attempt_ms = 0LL;

static BOOL (*orig_aps_baa_enabled)(id, SEL);
static BOOL (*orig_aps_use_multi)(id, SEL);
static BOOL (*orig_aps_dev_id_supported)(id, SEL);
static BOOL (*orig_aps_albert_supported)(id, SEL);
static void (*orig_aps_copy_identity)(id, SEL, SecIdentityRef *);
static BOOL (*orig_aps_underlying_changed)(id, SEL);

static void
unixnu_secure_zero(void *buf, size_t len)
{
    volatile unsigned char *p = (volatile unsigned char *)buf;
    for (size_t i = 0u; i < len; i++) {
        p[i] = 0u;
    }
}

static bool
unixnu_read_private_file(const char *path, size_t min_len, size_t cap, uint8_t *buf, size_t *out_len)
{
    if (out_len != NULL) {
        *out_len = 0u;
    }
    int fd = unixnu_open_retry(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return false;
    }
    /* Reject group-writable, world-readable, or world-writable private-key / passphrase files. */
    if ((st.st_mode & (S_IWGRP | S_IROTH | S_IWOTH)) != 0) {
        close(fd);
        return false;
    }
    if (st.st_size < (off_t)min_len || (size_t)st.st_size > cap) {
        close(fd);
        return false;
    }
    size_t target = (size_t)st.st_size;
    size_t off = 0u;
    while (off < target) {
        ssize_t r = read(fd, buf + off, target - off);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            close(fd);
            return false;
        }
        off += (size_t)r;
    }
    close(fd);
    if (out_len != NULL) {
        *out_len = off;
    }
    return true;
}

static void
unixnu_apsd_load_p12_locked(void)
{
    static const char *const k_p12_paths[2] = {
        UNIXNU_AUTH_APNS_P12_PRIMARY,
        UNIXNU_AUTH_APNS_P12_FALLBACK,
    };
    static const char *const k_pass_paths[2] = {
        UNIXNU_AUTH_APNS_PASS_PRIMARY,
        UNIXNU_AUTH_APNS_PASS_FALLBACK,
    };
    uint8_t *p12_buf = (uint8_t *)malloc(UNIXNU_AUTH_APNS_P12_MAX_BYTES);
    if (p12_buf == NULL) {
        return;
    }
    size_t p12_len = 0u;
    int chosen = -1;
    for (int i = 0; i < 2; i++) {
        if (unixnu_read_private_file(k_p12_paths[i], UNIXNU_AUTH_APNS_P12_MIN_BYTES,
                                     UNIXNU_AUTH_APNS_P12_MAX_BYTES, p12_buf, &p12_len)) {
            chosen = i;
            break;
        }
    }
    if (chosen < 0) {
        unixnu_apsd_log("PLJ110 APNS: p12 unreadable errno=%d uid=%d\n",
                        errno, (int)getuid());
        unixnu_secure_zero(p12_buf, UNIXNU_AUTH_APNS_P12_MAX_BYTES);
        free(p12_buf);
        return;
    }

    char pass_buf[UNIXNU_AUTH_APNS_PASS_MAX_BYTES + 1u];
    memset(pass_buf, 0, sizeof(pass_buf));
    size_t pass_len = 0u;
    if (unixnu_read_private_file(k_pass_paths[chosen], 0u, UNIXNU_AUTH_APNS_PASS_MAX_BYTES,
                                 (uint8_t *)pass_buf, &pass_len)) {
        pass_buf[pass_len] = '\0';
        pass_buf[strcspn(pass_buf, "\r\n")] = '\0';
    }

    @autoreleasepool {
        NSData *p12Data = [NSData dataWithBytes:p12_buf length:p12_len];
        NSString *p12Pass = [NSString stringWithUTF8String:pass_buf] ?: @"";
        NSDictionary *opts = @{ (__bridge id)kSecImportExportPassphrase : p12Pass };
        CFArrayRef items = NULL;
        OSStatus st = SecPKCS12Import((__bridge CFDataRef)p12Data, (__bridge CFDictionaryRef)opts, &items);
        if (st == errSecSuccess && items != NULL) {
            CFIndex cnt = CFArrayGetCount(items);
            for (CFIndex i = 0; i < cnt; i++) {
                CFTypeRef elem = CFArrayGetValueAtIndex(items, i);
                if (elem == NULL || CFGetTypeID(elem) != CFDictionaryGetTypeID()) {
                    continue;
                }
                CFTypeRef val = CFDictionaryGetValue((CFDictionaryRef)elem, kSecImportItemIdentity);
                if (val == NULL || CFGetTypeID(val) != SecIdentityGetTypeID()) {
                    continue;
                }
                SecIdentityRef ident = (SecIdentityRef)val;
                SecCertificateRef cert = NULL;
                SecKeyRef pkey = NULL;
                OSStatus c_st = SecIdentityCopyCertificate(ident, &cert);
                OSStatus k_st = SecIdentityCopyPrivateKey(ident, &pkey);
                if (c_st == errSecSuccess && cert != NULL && k_st == errSecSuccess && pkey != NULL) {
                    g_apsd_identity = (SecIdentityRef)CFRetain(ident);
                    unixnu_apsd_log("PLJ110 APNS: loaded standalone P12 identity (%s)\n", k_p12_paths[chosen]);
                }
                if (cert != NULL) CFRelease(cert);
                if (pkey != NULL) CFRelease(pkey);
                if (g_apsd_identity != NULL) break;
            }
            CFRelease(items);
        } else {
            unixnu_apsd_log("PLJ110 APNS: SecPKCS12Import status=%d\n", (int)st);
        }
    }

    unixnu_secure_zero(pass_buf, sizeof(pass_buf));
    unixnu_secure_zero(p12_buf, UNIXNU_AUTH_APNS_P12_MAX_BYTES);
    free(p12_buf);
}

static SecIdentityRef
unixnu_apsd_copy_identity(void)
{
    if (!g_is_apsd || g_disabled) {
        return NULL;
    }
    pthread_mutex_lock(&g_apsd_mu);
    if (g_apsd_identity != NULL) {
        SecIdentityRef out = (SecIdentityRef)CFRetain(g_apsd_identity);
        pthread_mutex_unlock(&g_apsd_mu);
        return out;
    }
    int64_t now = unixnu_monotonic_ms();
    if (g_apsd_last_attempt_ms == 0LL || (now - g_apsd_last_attempt_ms) >= UNIXNU_AUTH_RETRY_TTL_MS) {
        g_apsd_last_attempt_ms = now;
        unixnu_apsd_load_p12_locked();
    }
    SecIdentityRef out = g_apsd_identity != NULL ? (SecIdentityRef)CFRetain(g_apsd_identity) : NULL;
    pthread_mutex_unlock(&g_apsd_mu);
    return out;
}

static bool
unixnu_apsd_has_identity(void)
{
    SecIdentityRef ident = unixnu_apsd_copy_identity();
    if (ident != NULL) {
        CFRelease(ident);
        return true;
    }
    return false;
}

static BOOL
hook_aps_baa_enabled(id self, SEL _cmd)
{
    /* Default ON: non-SEP boards have no hardware BAA push identity; route apsd to Keychain/Albert/P12. */
    if (g_is_apsd && !g_disabled) return NO;
    BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_baa_enabled, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd) : NO;
}

static BOOL
hook_aps_use_multi(id self, SEL _cmd)
{
    if (g_is_apsd && !g_disabled) return NO;
    BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_use_multi, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd) : NO;
}

static BOOL
hook_aps_dev_id_supported(id self, SEL _cmd)
{
    if (g_is_apsd && !g_disabled) return NO;
    BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_dev_id_supported, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd) : NO;
}

static BOOL
hook_aps_albert_supported(id self, SEL _cmd)
{
    if (g_is_apsd && !g_disabled) return YES;
    BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_albert_supported, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd) : NO;
}

static void
hook_aps_copy_identity(id self, SEL _cmd, SecIdentityRef *outIdentity)
{
    SecIdentityRef ident = unixnu_apsd_copy_identity();
    if (ident != NULL) {
        if (outIdentity != NULL) {
            *outIdentity = ident;
        } else {
            CFRelease(ident);
        }
        return;
    }
    void (*fn)(id, SEL, SecIdentityRef *) = __atomic_load_n(&orig_aps_copy_identity, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd, outIdentity);
    }
}

static BOOL
hook_aps_underlying_changed(id self, SEL _cmd)
{
    if (unixnu_apsd_has_identity()) return NO;
    BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_underlying_changed, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd) : NO;
}

static void
install_apsd_hooks(void)
{
    unsigned mask = 0;
    mask |= unixnu_swizzle_method("APSIdentityUtilities", "baaPushIdentityEnabled", false,
                                (IMP)hook_aps_baa_enabled, (IMP *)&orig_aps_baa_enabled) ? 1u : 0u;
    mask |= unixnu_swizzle_method("APSIdentityUtilities", "useMultiIdentityProvider", false,
                                (IMP)hook_aps_use_multi, (IMP *)&orig_aps_use_multi) ? 2u : 0u;
    mask |= unixnu_swizzle_method("APSIdentityUtilities", "deviceIdentitySupported", false,
                                (IMP)hook_aps_dev_id_supported, (IMP *)&orig_aps_dev_id_supported) ? 4u : 0u;
    mask |= unixnu_swizzle_method("APSIdentityUtilities", "albertIdentitySupported", false,
                                (IMP)hook_aps_albert_supported, (IMP *)&orig_aps_albert_supported) ? 8u : 0u;
    mask |= unixnu_swizzle_method("APSKeychainClientIdentityProvider", "_copyClientIdentityFromKeychain:", false,
                                (IMP)hook_aps_copy_identity, (IMP *)&orig_aps_copy_identity) ? 16u : 0u;
    mask |= unixnu_swizzle_method("APSKeychainClientIdentityProvider", "hasUnderlyingIdentityChanged", false,
                                (IMP)hook_aps_underlying_changed, (IMP *)&orig_aps_underlying_changed) ? 32u : 0u;
    unixnu_apsd_log("PLJ110 APNS: apsd hooks mask=0x%x (want 0x3f)\n", mask);
}

/* ============================================================================
 * Module 7: AirDrop / rapportd SameAccountDevice Suppression (RPPairing only)
 * ============================================================================
 * Modeled on zus12873/unixnu-huanmeng 2026-12-06-airdrop-a2-1-rapport-compat:
 * When com.apple.private.alloy.nearby is unregistered (no SEP/BAA), same-Apple-ID
 * peers deadlock because RPPairing PairVerify succeeds with SameAccountDevice
 * (RPIdentity type 2) and suppresses the 6-digit AirDrop Code endpoint.
 * Strictly scoped to rapportd CUPairingSession labels starting with "RPPairing"
 * and sessionType 3 (PairVerifyClient) or 4 (PairVerifyServer). Leaves
 * CLinkCnx-*, AirPlay, HomePod, and all non-SameAccountDevice types untouched.
 */

static _Thread_local uint32_t t_rp_pairing_verify_depth = 0;
static void (*orig_cu_pairing_activate)(id, SEL) = NULL;
static BOOL (*orig_rp_verify_sig)(id, SEL, NSData *, NSData *, NSError **) = NULL;
static BOOL (*orig_rp_verify_sig_ptr)(id, SEL, const void *, size_t, const void *, size_t, NSError **) = NULL;
static NSData *(*orig_rp_ed_pk_data)(id, SEL) = NULL;
static const void *kUnixnuRPPairingWrappedKey = &kUnixnuRPPairingWrappedKey;

static bool
unixnu_rp_identity_is_same_account(id obj)
{
    SEL typeSel = sel_registerName("type");
    if (obj == nil || ![obj respondsToSelector:typeSel]) {
        return false;
    }
    int (*getType)(id, SEL) = (int (*)(id, SEL))objc_msgSend;
    return getType(obj, typeSel) == 2; /* RPIdentityTypeSameAccountDevice */
}

static void
unixnu_set_not_found_error(NSError **outError)
{
    if (outError != NULL) {
        *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:-6727 userInfo:nil];
    }
}

static BOOL
hook_rp_verify_sig(id self, SEL _cmd, NSData *sig, NSData *data, NSError **outError)
{
    if (!g_disabled && t_rp_pairing_verify_depth > 0 && unixnu_rp_identity_is_same_account(self)) {
        unixnu_set_not_found_error(outError);
        return NO;
    }
    BOOL (*fn)(id, SEL, NSData *, NSData *, NSError **) = __atomic_load_n(&orig_rp_verify_sig, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd, sig, data, outError) : NO;
}

static BOOL
hook_rp_verify_sig_ptr(id self, SEL _cmd, const void *sigPtr, size_t sigLen,
                       const void *dataPtr, size_t dataLen, NSError **outError)
{
    if (!g_disabled && t_rp_pairing_verify_depth > 0 && unixnu_rp_identity_is_same_account(self)) {
        unixnu_set_not_found_error(outError);
        return NO;
    }
    BOOL (*fn)(id, SEL, const void *, size_t, const void *, size_t, NSError **) =
        __atomic_load_n(&orig_rp_verify_sig_ptr, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd, sigPtr, sigLen, dataPtr, dataLen, outError) : NO;
}

static NSData *
hook_rp_ed_pk_data(id self, SEL _cmd)
{
    if (!g_disabled && t_rp_pairing_verify_depth > 0 && unixnu_rp_identity_is_same_account(self)) {
        return nil;
    }
    NSData *(*fn)(id, SEL) = __atomic_load_n(&orig_rp_ed_pk_data, __ATOMIC_ACQUIRE);
    return fn != NULL ? fn(self, _cmd) : nil;
}

static void
hook_cu_pairing_activate(id self, SEL _cmd)
{
    if (!g_disabled && self != nil && objc_getAssociatedObject(self, kUnixnuRPPairingWrappedKey) == nil) {
        SEL labelSel = sel_registerName("label");
        SEL sessionTypeSel = sel_registerName("sessionType");
        SEL getHandlerSel = sel_registerName("verifySignatureHandler");
        SEL setHandlerSel = sel_registerName("setVerifySignatureHandler:");
        if ([self respondsToSelector:labelSel] && [self respondsToSelector:sessionTypeSel] &&
            [self respondsToSelector:getHandlerSel] && [self respondsToSelector:setHandlerSel]) {
            NSString *label = ((NSString *(*)(id, SEL))objc_msgSend)(self, labelSel);
            int stype = ((int (*)(id, SEL))objc_msgSend)(self, sessionTypeSel);
            if ([label isKindOfClass:[NSString class]] && [label hasPrefix:@"RPPairing"] &&
                (stype == 3 || stype == 4)) {
                typedef BOOL (^VerifyBlock)(uint32_t, NSData *, NSData *, NSError **);
                VerifyBlock orig = ((VerifyBlock (*)(id, SEL))objc_msgSend)(self, getHandlerSel);
                if (orig != nil) {
                    VerifyBlock origCopy = [orig copy];
                    VerifyBlock wrapped = ^BOOL(uint32_t flags, NSData *data, NSData *sig, NSError **outError) {
                        t_rp_pairing_verify_depth++;
                        BOOL ok = origCopy(flags, data, sig, outError);
                        t_rp_pairing_verify_depth--;
                        return ok;
                    };
                    ((void (*)(id, SEL, VerifyBlock))objc_msgSend)(self, setHandlerSel, wrapped);
                    objc_setAssociatedObject(self, kUnixnuRPPairingWrappedKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                }
            }
        }
    }
    void (*fn)(id, SEL) = __atomic_load_n(&orig_cu_pairing_activate, __ATOMIC_ACQUIRE);
    if (fn != NULL) {
        fn(self, _cmd);
    }
}

static void
install_rapportd_hooks(void)
{
    (void)unixnu_swizzle_method("CUPairingSession", "activate", false,
                                (IMP)hook_cu_pairing_activate, (IMP *)&orig_cu_pairing_activate);
    (void)unixnu_swizzle_method("RPIdentity", "verifySignature:data:error:", false,
                                (IMP)hook_rp_verify_sig, (IMP *)&orig_rp_verify_sig);
    (void)unixnu_swizzle_method("RPIdentity", "verifySignaturePtr:signatureLen:dataPtr:dataLen:error:", false,
                                (IMP)hook_rp_verify_sig_ptr, (IMP *)&orig_rp_verify_sig_ptr);
    (void)unixnu_swizzle_method("RPIdentity", "edPKData", false,
                                (IMP)hook_rp_ed_pk_data, (IMP *)&orig_rp_ed_pk_data);
}

/* ============================================================================
 * Entrypoint & Lazy Framework Image Hook
 * ============================================================================ */

static pthread_mutex_t g_hook_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_in_add_image = 0;

static void
unixnu_install_active_hooks(void)
{
    if (g_disabled) {
        return;
    }
    pthread_mutex_lock(&g_hook_mu);
    if (g_is_cdpd) {
        install_cdpd_hooks();
    }
    if (g_is_cloudd) {
        install_cloudd_hooks();
    }
    if (g_is_apsd) {
        install_apsd_hooks();
    }
    if (g_is_rapportd) {
        install_rapportd_hooks();
    }
    if (g_is_icloud_auth_client) {
        install_auth_hooks();
    }
    pthread_mutex_unlock(&g_hook_mu);
}

static void
unixnu_image_added(const struct mach_header *hdr, intptr_t slide)
{
    (void)hdr;
    (void)slide;
    if (g_disabled || __atomic_load_n(&g_in_add_image, __ATOMIC_ACQUIRE) != 0) {
        return;
    }
    unixnu_install_active_hooks();
}

__attribute__((constructor))
static void
unixnu_ios_auth_compat_init(void)
{
    const char *pn = getprogname();
    if (pn != NULL && *pn != '\0') {
        strlcpy(g_proc, pn, sizeof(g_proc));
    }
    const char *v = getenv("UNIXNU_AUTH_VERBOSE");
    g_verbose = (v != NULL && strcmp(v, "1") == 0);

    if (unixnu_check_disable_sentinel()) {
        g_disabled = true;
        return;
    }

    g_is_akd = (strcmp(g_proc, "akd") == 0);
    g_is_preferences = (strcmp(g_proc, "Preferences") == 0);
    g_is_apsd = (strcmp(g_proc, "apsd") == 0);
    g_is_cdpd = (strcmp(g_proc, "cdpd") == 0);
    g_is_cloudd = (strcmp(g_proc, "cloudd") == 0);
    g_is_rapportd = (strcmp(g_proc, "rapportd") == 0);
    g_is_icloud_auth_client = g_is_akd ||
                              strcmp(g_proc, "accountsd") == 0 ||
                              strcmp(g_proc, "appleaccountd") == 0 ||
                              strcmp(g_proc, "Preferences") == 0 ||
                              strcmp(g_proc, "ind") == 0 ||
                              strcmp(g_proc, "familycircled") == 0;

    g_needs_kc_compat = g_is_icloud_auth_client || g_is_apsd || g_is_cdpd || g_is_cloudd ||
                        strcmp(g_proc, "bird") == 0 ||
                        strcmp(g_proc, "cloudphotod") == 0 ||
                        strcmp(g_proc, "photolibraryd") == 0 ||
                        strcmp(g_proc, "dataaccessd") == 0 ||
                        strcmp(g_proc, "calaccessd") == 0 ||
                        strcmp(g_proc, "com.apple.sbd") == 0 ||
                        strcmp(g_proc, "ProtectedCloudKeySyncing") == 0 ||
                        strcmp(g_proc, "fileproviderd") == 0 ||
                        strcmp(g_proc, "ckdiscretionaryd") == 0 ||
                        strcmp(g_proc, "identityservicesd") == 0 ||
                        strcmp(g_proc, "nsurlsessiond") == 0 ||
                        strcmp(g_proc, "appstored") == 0 ||
                        strcmp(g_proc, "AppStore") == 0 ||
                        strcmp(g_proc, "itunesstored") == 0 ||
                        g_is_rapportd;

    unixnu_install_active_hooks();
    if (g_is_cdpd || g_is_cloudd || g_is_apsd || g_is_rapportd || g_is_icloud_auth_client) {
        __atomic_store_n(&g_in_add_image, 1, __ATOMIC_RELEASE);
        _dyld_register_func_for_add_image(unixnu_image_added);
        __atomic_store_n(&g_in_add_image, 0, __ATOMIC_RELEASE);
    }
}
