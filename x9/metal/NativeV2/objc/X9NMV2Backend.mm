// SPDX-License-Identifier: MIT
// The single IOKit seam of the NativeMetal V2 line: opens the SweetX9Render user client
// (type 0) and exposes it to x9nm as an ops table. Nothing else in x9/metal/NativeV2 calls IOKit.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <stdio.h>
#include "x9nm.h"

#define X9NMV2_SERVICE "SweetX9Render"

struct X9NMV2Connection { io_connect_t port; };

static int32_t x9nmv2_call(void *ctx, uint32_t op, const void *in, size_t in_bytes, void *out, size_t out_bytes) {
    auto *c = (X9NMV2Connection *)ctx;
    size_t actual = out_bytes;
    kern_return_t kr = IOConnectCallStructMethod(c->port, op, in, in_bytes, out, out_bytes ? &actual : NULL);
    if (kr == KERN_SUCCESS && actual != out_bytes) return kIOReturnUnderrun;
    return (int32_t)kr;
}
static void *x9nmv2_map(void *ctx, uint32_t memory_type, uint64_t *bytes) {
    auto *c = (X9NMV2Connection *)ctx;
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(c->port, memory_type, mach_task_self(), &address, &size, kIOMapAnywhere) != KERN_SUCCESS) return NULL;
    *bytes = size;
    return (void *)(uintptr_t)address;
}
static int32_t x9nmv2_unmap(void *ctx, uint32_t memory_type, void *address) {
    auto *c = (X9NMV2Connection *)ctx;
    return (int32_t)IOConnectUnmapMemory64(c->port, memory_type, mach_task_self(), (mach_vm_address_t)(uintptr_t)address);
}
static void x9nmv2_close(void *ctx) {
    auto *c = (X9NMV2Connection *)ctx;
    IOServiceClose(c->port);
    delete c;
}

extern "C" bool x9nmv2_backend_open(X9nmBackendOps *ops, uint64_t *registry_id, char *why, size_t why_size) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(X9NMV2_SERVICE));
    if (!service) { snprintf(why, why_size, "%s service missing", X9NMV2_SERVICE); return false; }
    IORegistryEntryGetRegistryEntryID(service, registry_id);
    auto *conn = new X9NMV2Connection{IO_OBJECT_NULL};
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &conn->port);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) { delete conn; snprintf(why, why_size, "IOServiceOpen=0x%08x", kr); return false; }
    *ops = (X9nmBackendOps){X9NM_BACKEND_OPS_ABI, 0, conn, x9nmv2_call, x9nmv2_map, x9nmv2_unmap, x9nmv2_close};
    return true;
}

// For an ops table x9nm_device_open refused (x9nm never took ownership).
extern "C" void x9nmv2_backend_discard(X9nmBackendOps *ops) {
    if (ops && ops->ctx) x9nmv2_close(ops->ctx);
    if (ops) ops->ctx = NULL;
}
