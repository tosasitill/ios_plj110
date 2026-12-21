/*
 * PLJ110 CommCenter call-domain adapter (iOS 27 / 24A446, arm64e).
 *
 * On the PLJ110 the MediaTek modem runs the IMS stack itself: MIPC 0a05 reads
 * the real IMS registration (state 2 on both SIMs in r2199) and a QMI VOICE
 * dial reaches MIPC 0901, where the modem picks IMS (VoNR/VoLTE) or CS by
 * itself. CommCenter instead assumes Apple's AP-side IMS client. Its own IMS
 * registration therefore stays false, every dial is classified as a CS call,
 * and for carriers whose bundle sets IMSConfig.Voice.BlockCallsOverCS (CBN
 * 46015, a CS-less NR carrier) the call is ended before any QMI request with
 *   "### CallDeny: Ending CS call ... due to BlockCSCall".
 *
 * This library answers only that bundle policy with false, so the dial goes
 * to the modem. It does not report IMS registration, signal bars, service
 * masks or any other state, and it leaves the carrier bundle and its
 * signature untouched. If the modem cannot place the call, the call fails
 * with the modem's real result.
 *
 * Mechanism: sd::IMSSubscriberConfig::carrierBlocksCallsOverCS(bool) const in
 * libSystemDetermination.dylib is only reached through the class vtable.
 * Find the function, find the vtable slots that point at it in that image's
 * constant data, recover each slot's pointer-authentication discriminator
 * from its current value, and store our function signed the same way. Every
 * step is checked; on any mismatch nothing is written and the reason goes to
 * the kernel log via kern.plj110_cc_note.
 */
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <os/log.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#define TARGET_SYMBOL "_ZNK2sd19IMSSubscriberConfig24carrierBlocksCallsOverCSEb"
#define TARGET_IMAGE "/libSystemDetermination.dylib"
#define TARGET_KEY "BlockCallsOverCS"

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...)
{
    char text[184];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(text)) n = (int)sizeof(text) - 1;
    os_log(OS_LOG_DEFAULT, "PLJ110 CC: %{public}s", text);
    sysctlbyname("kern.plj110_cc_note", NULL, NULL, text, (size_t)n);
}

static bool plj110_blocks_calls_over_cs(const void *self, bool operator_bundle)
{
    (void)self;
    static _Atomic unsigned calls;
    unsigned n = atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed);
    if (n < 4 || (n & 1023) == 0)
        note("BlockCallsOverCS (%s bundle) read #%u -> false; the modem selects the voice domain",
             operator_bundle ? "operator" : "carrier", n + 1);
    return false;
}

struct image {
    const struct mach_header_64 *mh;
    intptr_t slide;
};

static bool find_image(struct image *out)
{
    uint32_t count = _dyld_image_count();
    for (uint32_t i = 0; i < count; i++) {
        const char *name = _dyld_get_image_name(i);
        size_t len = name ? strlen(name) : 0, tail = sizeof(TARGET_IMAGE) - 1;
        if (len < tail || strcmp(name + len - tail, TARGET_IMAGE)) continue;
        out->mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
        out->slide = _dyld_get_image_vmaddr_slide(i);
        return out->mh && out->mh->magic == MH_MAGIC_64;
    }
    return false;
}

#define FOR_EACH_SEGMENT(img, seg)                                                         \
    for (const struct load_command *lc_ = (const void *)((img)->mh + 1), *end_ = (const void *)\
         ((const uint8_t *)((img)->mh + 1) + (img)->mh->sizeofcmds);                        \
         lc_ < end_; lc_ = (const void *)((const uint8_t *)lc_ + lc_->cmdsize))              \
        for (const struct segment_command_64 *seg = lc_->cmd == LC_SEGMENT_64 ? (const void *)lc_ : NULL; \
             seg; seg = NULL)

static const struct section_64 *find_section(const struct image *img, const char *segname, const char *sectname)
{
    FOR_EACH_SEGMENT(img, seg) {
        if (strncmp(seg->segname, segname, 16)) continue;
        const struct section_64 *s = (const void *)(seg + 1);
        for (uint32_t i = 0; i < seg->nsects; i++)
            if (!strncmp(s[i].sectname, sectname, 16)) return &s[i];
    }
    return NULL;
}

/* Fallback when the symbol is not exported: the function is the one that
 * materialises the "BlockCallsOverCS" key with adrp/add into x2. */
static uintptr_t find_by_key(const struct image *img)
{
    const struct section_64 *cs = find_section(img, "__TEXT", "__cstring");
    const struct section_64 *tx = find_section(img, "__TEXT", "__text");
    if (!cs || !tx) return 0;
    const char *base = (const char *)(cs->addr + img->slide);
    uintptr_t key = 0;
    for (uint64_t off = 0; off + sizeof(TARGET_KEY) <= cs->size; off++)
        if ((off == 0 || base[off - 1] == 0) && !memcmp(base + off, TARGET_KEY, sizeof(TARGET_KEY))) {
            key = (uintptr_t)(base + off);
            break;
        }
    if (!key) return 0;
    const uint32_t *code = (const uint32_t *)(tx->addr + img->slide);
    uint64_t words = tx->size / 4;
    for (uint64_t i = 0; i + 1 < words; i++) {
        uint32_t a = code[i], b = code[i + 1];
        if ((a & 0x9f00001f) != 0x90000002 || (b & 0xffc003ff) != 0x91000042) continue; /* adrp x2 / add x2,x2 */
        uintptr_t pc = (uintptr_t)&code[i];
        int64_t imm = (int64_t)((((a >> 5) & 0x7ffff) << 2) | ((a >> 29) & 3)) << 12;
        if (imm & (1LL << 32)) imm -= 1LL << 33;
        uintptr_t target = (pc & ~(uintptr_t)0xfff) + (uintptr_t)imm + ((b >> 10) & 0xfff);
        if (target != key) continue;
        for (uint64_t j = i; j > 0 && i - j < 64; j--)
            if (code[j] == 0xd503237f) return (uintptr_t)&code[j]; /* pacibsp */
        return 0;
    }
    return 0;
}

static int recover_discriminator(void *const *slot, uintptr_t fn, void *raw, bool *addr_div)
{
    for (uint32_t d = 0; d <= 0xffff; d++) {
        if (ptrauth_sign_unauthenticated((void *)fn, ptrauth_key_asia,
                ptrauth_blend_discriminator(slot, d)) == raw) { *addr_div = true; return (int)d; }
    }
    for (uint32_t d = 0; d <= 0xffff; d++) {
        if (ptrauth_sign_unauthenticated((void *)fn, ptrauth_key_asia, d) == raw) { *addr_div = false; return (int)d; }
    }
    return -1;
}

static void install(void)
{
    struct image img;
    if (!find_image(&img)) { note("libSystemDetermination not loaded; BlockCallsOverCS unchanged"); return; }
    uintptr_t fn = 0;
    void *sym = dlsym(RTLD_DEFAULT, TARGET_SYMBOL);
    if (sym) fn = (uintptr_t)ptrauth_strip(sym, ptrauth_key_asia);
    uintptr_t by_key = find_by_key(&img);
    if (!fn) fn = by_key;
    if (!fn || (by_key && by_key != fn)) {
        note("carrierBlocksCallsOverCS not identified (dlsym %p, key scan %p); unchanged", sym, (void *)by_key);
        return;
    }
    unsigned found = 0, patched = 0;
    FOR_EACH_SEGMENT(&img, seg) {
        if (strncmp(seg->segname, "__AUTH_CONST", 16) && strncmp(seg->segname, "__DATA_CONST", 16) &&
            strncmp(seg->segname, "__AUTH", 16) && strncmp(seg->segname, "__DATA", 16)) continue;
        void **p = (void **)(seg->vmaddr + img.slide);
        uint64_t n = seg->vmsize / sizeof(void *);
        for (uint64_t i = 0; i < n; i++) {
            void *raw = p[i];
            if ((uintptr_t)ptrauth_strip(raw, ptrauth_key_asia) != fn) continue;
            found++;
            bool addr_div = false;
            int d = recover_discriminator((void *const *)&p[i], fn, raw, &addr_div);
            if (d < 0) { note("slot %p in %.16s: discriminator not recovered; left unchanged", (void *)&p[i], seg->segname); continue; }
            void *mine = (void *)ptrauth_strip((void *)plj110_blocks_calls_over_cs, ptrauth_key_asia);
            void *value = addr_div
                ? ptrauth_sign_unauthenticated(mine, ptrauth_key_asia, ptrauth_blend_discriminator(&p[i], d))
                : ptrauth_sign_unauthenticated(mine, ptrauth_key_asia, d);
            vm_address_t page = (vm_address_t)&p[i] & ~(vm_address_t)(vm_page_size - 1);
            kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, false,
                                          VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
            if (kr != KERN_SUCCESS) { note("slot %p: vm_protect write kr=%d; left unchanged", (void *)&p[i], kr); continue; }
            p[i] = value;
            bool ok = p[i] == value;
            kern_return_t kr2 = vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ);
            note("slot %p in %.16s disc 0x%04x%s -> adapter, readback %s, reprotect kr=%d",
                 (void *)&p[i], seg->segname, d, addr_div ? "+addr" : "", ok ? "ok" : "FAILED", kr2);
            patched += ok;
        }
    }
    note("carrierBlocksCallsOverCS %p (%s): %u vtable slot(s), %u redirected", (void *)fn,
         sym ? "exported" : "key scan", found, patched);
}

__attribute__((constructor)) static void plj110_cc_compat_init(void)
{
    const char *name = getprogname();
    if (!name || strcmp(name, "CommCenter")) return;
    install();
}
