// SPDX-License-Identifier: MIT
// The single IOKit seam of the NativeMetal V2 line: opens the PLJ110Render user client
// (type 0) and exposes it to plj110nm as an ops table. Nothing else in plj110/metal/NativeV2 calls IOKit.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <atomic>
#include <mutex>
#include <stdio.h>
#include "plj110nm.h"

#define PLJ110NMV2_SERVICE "PLJ110Render"
#define PLJ110NMV2_RENDER_ABI 1u
#define PLJ110NMV2_RENDER_SCOPE_CLIENT 1u
#define PLJ110NMV2_RENDER_SCOPE_OP 14u

struct PLJ110NMV2ScopeRequest {
    uint32_t abi;
    uint32_t operation;
    uint64_t address;
    uint64_t bytes;
};
static_assert(sizeof(PLJ110NMV2ScopeRequest) == 24, "PLJ110RenderScopeRequest ABI");

static std::mutex g_scope_lock;
static io_connect_t g_scope_port = IO_OBJECT_NULL;
static int g_scope_state = 0; // 0 untried, 1 open, -1 unavailable
static std::atomic<bool> g_scope_off{false};
static std::atomic<uint64_t> g_scope_ops{0}, g_scope_reg{0}, g_scope_acq{0}, g_scope_hold{0}, g_scope_fail{0};

struct PLJ110NMV2Connection { io_connect_t port; };

static int32_t plj110nmv2_call(void *ctx, uint32_t op, const void *in, size_t in_bytes, void *out, size_t out_bytes) {
    auto *c = (PLJ110NMV2Connection *)ctx;
    size_t actual = out_bytes;
    kern_return_t kr = IOConnectCallStructMethod(c->port, op, in, in_bytes, out, out_bytes ? &actual : NULL);
    if (kr == KERN_SUCCESS && actual != out_bytes) return kIOReturnUnderrun;
    return (int32_t)kr;
}
static void *plj110nmv2_map(void *ctx, uint32_t memory_type, uint64_t *bytes) {
    auto *c = (PLJ110NMV2Connection *)ctx;
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(c->port, memory_type, mach_task_self(), &address, &size, kIOMapAnywhere) != KERN_SUCCESS) return NULL;
    *bytes = size;
    return (void *)(uintptr_t)address;
}
static int32_t plj110nmv2_unmap(void *ctx, uint32_t memory_type, void *address) {
    auto *c = (PLJ110NMV2Connection *)ctx;
    return (int32_t)IOConnectUnmapMemory64(c->port, memory_type, mach_task_self(), (mach_vm_address_t)(uintptr_t)address);
}
static void plj110nmv2_close(void *ctx) {
    auto *c = (PLJ110NMV2Connection *)ctx;
    IOServiceClose(c->port);
    delete c;
}

extern "C" bool plj110nmv2_backend_open(PLJ110NmBackendOps *ops, uint64_t *registry_id, char *why, size_t why_size) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PLJ110NMV2_SERVICE));
    if (!service) { snprintf(why, why_size, "%s service missing", PLJ110NMV2_SERVICE); return false; }
    IORegistryEntryGetRegistryEntryID(service, registry_id);
    auto *conn = new PLJ110NMV2Connection{IO_OBJECT_NULL};
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &conn->port);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) { delete conn; snprintf(why, why_size, "IOServiceOpen=0x%08x", kr); return false; }
    *ops = (PLJ110NmBackendOps){PLJ110NM_BACKEND_OPS_ABI, 0, conn, plj110nmv2_call, plj110nmv2_map, plj110nmv2_unmap, plj110nmv2_close};
    return true;
}

// For an ops table plj110nm_device_open refused (plj110nm never took ownership).
extern "C" void plj110nmv2_backend_discard(PLJ110NmBackendOps *ops) {
    if (ops && ops->ctx) plj110nmv2_close(ops->ctx);
    if (ops) ops->ctx = NULL;
}

// Frontend cache scope (PLJ110RenderScope on a type-1 connection, ABI v1 op 14):
// tells the kernel which host-imported BOs belong to this frontend and which are
// actively referenced by pending command buffers, enabling per-job cache skip.
extern "C" bool plj110nmv2_cache_scope(uint32_t operation, uint64_t address, uint64_t bytes) {
    if (g_scope_off.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> g(g_scope_lock);
    if (g_scope_state == 0) {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PLJ110NMV2_SERVICE));
        kern_return_t kr = service ? IOServiceOpen(service, mach_task_self(), PLJ110NMV2_RENDER_SCOPE_CLIENT, &g_scope_port) : KERN_FAILURE;
        if (service) IOObjectRelease(service);
        g_scope_state = (kr == KERN_SUCCESS) ? 1 : -1;
        if (g_scope_state < 0) g_scope_off.store(true, std::memory_order_relaxed);
    }
    if (g_scope_state != 1) return false;
    PLJ110NMV2ScopeRequest req = {PLJ110NMV2_RENDER_ABI, operation, address, bytes};
    kern_return_t kr = IOConnectCallStructMethod(g_scope_port, PLJ110NMV2_RENDER_SCOPE_OP, &req, sizeof req, NULL, NULL);
    g_scope_ops.fetch_add(1, std::memory_order_relaxed);
    if (kr == KERN_SUCCESS) {
        if (operation == 1u) g_scope_reg.fetch_add(1, std::memory_order_relaxed);
        else if (operation == 3u) g_scope_acq.fetch_add(1, std::memory_order_relaxed);
        else if (operation == 5u) g_scope_hold.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    g_scope_fail.fetch_add(1, std::memory_order_relaxed);
    if (kr == kIOReturnUnsupported) {
        g_scope_state = -1;
        g_scope_off.store(true, std::memory_order_relaxed);
    }
    return false;
}

extern "C" size_t plj110nmv2_cache_scope_status(char *out, size_t size) {
    return (size_t)snprintf(out, size, " scope: state=%d ops=%llu reg=%llu acq=%llu hold=%llu fail=%llu",
                            g_scope_state,
                            (unsigned long long)g_scope_ops.load(std::memory_order_relaxed),
                            (unsigned long long)g_scope_reg.load(std::memory_order_relaxed),
                            (unsigned long long)g_scope_acq.load(std::memory_order_relaxed),
                            (unsigned long long)g_scope_hold.load(std::memory_order_relaxed),
                            (unsigned long long)g_scope_fail.load(std::memory_order_relaxed));
}
