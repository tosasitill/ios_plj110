// SPDX-License-Identifier: MIT
// The single IOKit seam of the NativeMetal V2 line: opens the PLJ110Render user client
// (type 0) and exposes it to plj110nm as an ops table. Nothing else in plj110/metal/NativeV2 calls IOKit.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <stdio.h>
#include "plj110nm.h"

#define PLJ110NMV2_SERVICE "PLJ110Render"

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
