/* 24A446 type-zero vendor routing for stock bluetoothd, mirroring the
 * 20H392 PLJ110Vendor16 approach: in-process COW text edits only, no Apple
 * file rewritten, no vendor success faked.
 *
 * Binary evidence (bluetoothd UUID 8E49197B-E6BC-3F3B-A8D3-DF4BEDD37F01,
 * SHA256 cfd94854...cb1, arm64e):
 *  - Chip enum lives at object+0x350. 0 = THIRD_PARTY_DONGLE,
 *    1..1999 Broadcom (25 = BCM_4399), 2000..3999 Apple,
 *    3000 Apple N1, 4000 APPLE_VIRTUAL, 5000/5001 MTK/SRS.
 *  - Derived ctor 0x1004a4560 and base ctor 0x1004a5190 both take the
 *    enum in w1 and save it with `mov x20, x1` (0xaa0103f4) at
 *    0x1004a4580 / 0x1004a51a4 -- the same shape PLJ110Vendor16 patched.
 *  - Vtable slot 503 (derived) / 499 (base) is the chip setter
 *    `str w1, [x0, #0x350]; mov w0, #0; ret` at 0x1004a7654 /
 *    0x1004ed784.
 *  - VSC support computation 0x1004e9d9c zeroes a 0x2a6-byte bitmap at
 *    object+0xa8, then sets bits per chip range. Chip 0 falls through
 *    every range (BCM/Apple/MTK/virtual) to 0x1004ea9b4, which only
 *    special-cases chip 6000 and otherwise leaves the bitmap empty:
 *    a third-party dongle supports no vendor VSCs, so the stock stack
 *    never issues Broadcom private commands the MT6653 must reject,
 *    and unsupported vendor operations keep their native
 *    NOT_IMPLEMENTED answers. Standard HCI is untouched.
 *
 * The bridge therefore forces the stored enum to 0 in the base ctor
 * and at the setter. The derived ctor's x20 is deliberately left
 * alone: its capability defaults are keyed on x20, and zeroing it
 * disabled every modern LE capability (extended advertising,
 * advertising sets, maxAdvHandles=0, a single advertising instance),
 * so the non-connectable secondary instance that carries NearbyInfo
 * could never allocate and no advertising HCI command was ever
 * issued (unified-20261218-1419: background sessions AppleMFG:0,
 * Stack supports 1 instance, only LE Set Random Address on the wire).
 * The MT6653 does support extended advertising/scanning in HCI, so
 * the stock capability defaults describe the controller truthfully;
 * the stored chip stays 0, the VSC bitmap stays empty, and no
 * Broadcom private command is issued. It does not rewrite controller
 * identity (HCI manufacturer stays whatever the MT6653 reports),
 * does not invent completions, and does not translate Broadcom VSCs
 * into MTK commands: inapplicable vendor steps are skipped by the
 * stock stack's own type-0 path.
 *
 * Injected by the kernel exec-env hook (plj110_bt_vendor_exec_env.inc),
 * default on, opt out with boot-arg plj110_bt_vendor=0 or env
 * PLJ110_BT_VENDOR=0. Any contract mismatch leaves bluetoothd unmodified.
 */
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <os/log.h>
#include <sys/sysctl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <libkern/OSCacheControl.h>

static const uint8_t kBluetoothdUUID[16] = {
    0x8e, 0x49, 0x19, 0x7b, 0xe6, 0xbc, 0x3f, 0x3b,
    0xa8, 0xd3, 0xdf, 0x4b, 0xed, 0xd3, 0x7f, 0x01,
};

struct edit {
    uint64_t va;
    uint32_t before;
    uint32_t after;
};

static const struct edit kEdits[] = {
    /* Derived ctor x20 is NOT edited (see header): capability defaults
     * keyed on it must keep the modern LE advertising capabilities.
     * Base ctor: mov x20, x1 -> mov x20, xzr; stored to object+0x350. */
    {0x1004a51a4, 0xaa0103f4, 0xaa1f03f4},
    /* Derived chip setter: str w1, [x0, #0x350] -> str wzr, [x0, #0x350]. */
    {0x1004a7654, 0xb9035001, 0xb903501f},
    /* Base chip setter: same. */
    {0x1004ed784, 0xb9035001, 0xb903501f},
};

/* Read-only guards beyond the edit sites: ctor prologues, setter tails,
 * and the chip-0 fallthrough of the VSC support computation. */
static const struct edit kGuards[] = {
    {0x1004a4560, 0xd503237f, 0}, /* derived ctor pacibsp */
    {0x1004a4580, 0xaa0103f4, 0}, /* derived mov x20, x1 kept for capability defaults */
    {0x1004a5190, 0xd503237f, 0}, /* base ctor pacibsp */
    {0x1004a4588, 0x94000302, 0}, /* derived -> base ctor bl */
    {0x1004a51f4, 0xb9035274, 0}, /* base str w20, [x19, #0x350] */
    {0x1004a7658, 0x52800000, 0}, /* derived setter mov w0, #0 */
    {0x1004ed788, 0x52800000, 0}, /* base setter mov w0, #0 */
    {0x1004e9d9c, 0xd503237f, 0}, /* VSC support fn pacibsp */
    {0x1004ea9b4, 0x5282ee08, 0}, /* chip-0 fallthrough mov w8, #6000 */
    {0x1004ea9bc, 0x540066c1, 0}, /* b.ne to empty-bitmap log path */
};

/* Observable even if os_log format strings are not extracted by the
 * offline decoder. The sysctl note is authoritative: the marker file
 * lives in a root-owned 0755 directory and bluetoothd does not run as
 * root, so its open fails (2026-12-17: no vendor27.log despite the
 * constructor running); report that errno in the note instead of
 * silently dropping it. */
static void plj110_mark(const char *stage)
{
    int fd = open("/private/var/plj110/bluetooth/24A446/vendor27.log",
                  O_WRONLY | O_CREAT | O_APPEND, 0644);
    int file_errno = fd >= 0 ? 0 : errno;
    if (fd >= 0) {
        char buf[160];
        int n = snprintf(buf, sizeof(buf), "pid=%d stage=%s\n",
                         (int)getpid(), stage);
        if (n > 0) (void)write(fd, buf, (size_t)n);
        close(fd);
    }
    os_log(OS_LOG_DEFAULT, "PLJ110 vendor27: stage %{public}s", stage);
    char note[192];
    int nn = snprintf(note, sizeof(note),
                      "vendor27 pid=%d stage=%s file_errno=%d",
                      (int)getpid(), stage, file_errno);
    if (nn > 0) sysctlbyname("kern.plj110_ui_note", NULL, NULL, note, (size_t)nn);
}

static os_log_t plj110_log(void)
{
    static os_log_t log;
    if (!log) log = os_log_create("com.plj110.bluetooth", "vendor27");
    return log;
}

__attribute__((constructor))
static void plj110_vendor27_install(void)
{
    plj110_mark("constructor-enter");
    const char *selection = getenv("PLJ110_BT_VENDOR");
    if (selection && !strcmp(selection, "0")) { plj110_mark("disabled-env"); return; }

    /* Image 0 is not the main executable once DYLD_INSERT_LIBRARIES is
     * set -- it is this bridge. Assuming image 0 made every bluetoothd
     * restart exit at path-mismatch before the UUID/guard checks, so
     * the chip stayed BCM_4399 (plj110-20261217-224639). Pick the one
     * MH_EXECUTE image, as PLJ110H4Transport does, and take its slide. */
    const struct mach_header_64 *header = NULL;
    const char *path = NULL;
    uint32_t exe_index = UINT32_MAX;
    for (uint32_t i = 0, count = _dyld_image_count(); i < count; i++) {
        const struct mach_header_64 *m =
            (const struct mach_header_64 *)_dyld_get_image_header(i);
        if (m && m->magic == MH_MAGIC_64 && m->filetype == MH_EXECUTE) {
            header = m; path = _dyld_get_image_name(i); exe_index = i; break;
        }
    }
    const char *base = path ? strrchr(path, '/') : NULL;
    base = base ? base + 1 : path;
    if (!header || !base || strcmp(base, "bluetoothd")) {
        plj110_mark("path-mismatch"); return;
    }
    if (header->magic != MH_MAGIC_64 || header->cputype != CPU_TYPE_ARM64) {
        plj110_mark("header-mismatch"); return;
    }

    const uint8_t *cursor = (const uint8_t *)(header + 1);
    const uint8_t *uuid = NULL;
    for (uint32_t i = 0; i < header->ncmds; i++) {
        const struct load_command *lc = (const struct load_command *)cursor;
        if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(struct uuid_command))
            uuid = ((const struct uuid_command *)lc)->uuid;
        cursor += lc->cmdsize;
    }
    if (!uuid || memcmp(uuid, kBluetoothdUUID, sizeof(kBluetoothdUUID))) {
        plj110_mark("uuid-mismatch");
        os_log_error(plj110_log(), "PLJ110 vendor27: unexpected bluetoothd UUID; no text changed");
        return;
    }
    intptr_t slide = _dyld_get_image_vmaddr_slide(exe_index);

    for (size_t i = 0; i < sizeof(kGuards) / sizeof(kGuards[0]); i++) {
        uint32_t word = *(const uint32_t *)(uintptr_t)(kGuards[i].va + slide);
        if (word != kGuards[i].before) {
            plj110_mark("guard-mismatch");
            os_log_error(plj110_log(),
                         "PLJ110 vendor27: unexpected guard at %{public}llx; no text changed",
                         (unsigned long long)kGuards[i].va);
            return;
        }
    }
    for (size_t i = 0; i < sizeof(kEdits) / sizeof(kEdits[0]); i++) {
        uint32_t word = *(const uint32_t *)(uintptr_t)(kEdits[i].va + slide);
        if (word != kEdits[i].before) {
            plj110_mark("instruction-mismatch");
            os_log_error(plj110_log(),
                         "PLJ110 vendor27: unexpected instruction at %{public}llx; no text changed",
                         (unsigned long long)kEdits[i].va);
            return;
        }
    }

    /* Preflight every page before modifying any instruction, the way a
     * debugger plants a breakpoint: R|W|COPY, write, back to R|X.
     * Single-word edits only, so arm64e PAC return signing is untouched. */
    vm_size_t page = (vm_size_t)vm_page_size;
    vm_address_t pages[sizeof(kEdits) / sizeof(kEdits[0])];
    unsigned page_count = 0;
    for (size_t i = 0; i < sizeof(kEdits) / sizeof(kEdits[0]); i++) {
        vm_address_t p = (vm_address_t)(kEdits[i].va + slide) & ~(page - 1);
        unsigned j;
        for (j = 0; j < page_count && pages[j] != p; j++) {}
        if (j != page_count) continue;
        kern_return_t kr = vm_protect(mach_task_self(), p, page, FALSE,
                                      VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
        if (kr) {
            for (j = 0; j < page_count; j++)
                vm_protect(mach_task_self(), pages[j], page, FALSE,
                           VM_PROT_READ | VM_PROT_EXECUTE);
            plj110_mark("cow-protect-failed");
            os_log_error(plj110_log(), "PLJ110 vendor27: COW text protection failed (%d); no text changed", kr);
            return;
        }
        pages[page_count++] = p;
    }
    for (size_t i = 0; i < sizeof(kEdits) / sizeof(kEdits[0]); i++) {
        uint32_t *at = (uint32_t *)(uintptr_t)(kEdits[i].va + slide);
        *at = kEdits[i].after;
        sys_icache_invalidate(at, sizeof(uint32_t));
    }
    for (unsigned j = 0; j < page_count; j++) {
        kern_return_t kr = vm_protect(mach_task_self(), pages[j], page, FALSE,
                                      VM_PROT_READ | VM_PROT_EXECUTE);
        if (kr) {
            os_log_fault(plj110_log(), "PLJ110 vendor27: patched text page R|X failed (%d)", kr);
            abort();
        }
    }
    plj110_mark("type0-installed");
    os_log(plj110_log(),
           "PLJ110 vendor27: native type0 routing installed; unsupported vendor ops stay NOT_IMPLEMENTED");
}
