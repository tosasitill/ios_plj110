/* SPDX-License-Identifier: MIT */
/* x9nm_* C ABI v0: ObjC++ Metal frontend <-> Rust planner/emitter (rust/x9nm-ffi).
 * Hand-written; tools/check_ffi_header.py checks it against the Rust exports and layouts. */
#ifndef X9NM_H
#define X9NM_H
#include <stddef.h>
#include <stdint.h>
#include "../schema/include/x9nm/resource_contract.h"
#include "../schema/include/x9nm/fence_contract.h"
#include "../schema/include/x9nm/command_batch.h"
#ifdef __cplusplus
extern "C" {
#endif

#define X9NM_ABI_VERSION 0u
#define X9NM_BACKEND_OPS_ABI 1u

enum {
    X9NM_OK = 0,
    X9NM_ERR_INVALID_ARG = -1,
    X9NM_ERR_BACKEND = -2,
    X9NM_ERR_PLAN = -3,
    X9NM_ERR_UNSUPPORTED = -5,
    X9NM_ERR_FAULT = -6,
    X9NM_ERR_NO_MEMORY = -7,
    X9NM_ERR_TIMEOUT = -10,
    X9NM_ERR_LOST = -11,
    X9NM_ERR_PANIC = -99,
};

typedef struct X9nmDevice X9nmDevice;
typedef struct X9nmBatch X9nmBatch;

/* The SweetX9Render user client, as the frontend opened it. call returns the kern_return_t. */
typedef struct X9nmBackendOps {
    uint32_t abi; /* X9NM_BACKEND_OPS_ABI */
    uint32_t reserved;
    void *ctx;
    int32_t (*call)(void *ctx, uint32_t op, const void *in, size_t in_bytes, void *out, size_t out_bytes);
    void *(*map_cpu)(void *ctx, uint32_t memory_type, uint64_t *bytes);
    int32_t (*unmap_cpu)(void *ctx, uint32_t memory_type, void *address);
    void (*close)(void *ctx); /* once, from x9nm_device_close, after all kernel objects are released */
} X9nmBackendOps;

typedef struct X9nmDeviceInfo {
    uint32_t abi_version;
    uint32_t kernel_abi; /* 1, or 2 when QUERY_CAPS2 answered */
    uint32_t capabilities;
    uint32_t shader_cores;
    uint64_t gpu_id;
    uint64_t shader_present;
    uint64_t timestamp_frequency;
    uint64_t va_start;
    uint64_t va_end;
    uint64_t max_buffer_bytes;
    uint64_t max_client_bytes;
    uint64_t address_space_generation;
    uint64_t fence_wait_timeout_ms;
} X9nmDeviceInfo;

uint32_t x9nm_abi_version(void);
uint64_t x9nm_fence_wait_timeout_ms(const char *env_value);
int32_t x9nm_device_open(const X9nmBackendOps *ops, const char *env_timeout, X9nmDevice **out);
uint32_t x9nm_copy_open_error(char *buf, uint32_t len);
void x9nm_device_close(X9nmDevice *dev);
uint32_t x9nm_device_copy_last_error(const X9nmDevice *dev, char *buf, uint32_t len);
int32_t x9nm_device_info(const X9nmDevice *dev, X9nmDeviceInfo *out);
uint32_t x9nm_device_held_count(const X9nmDevice *dev);

int32_t x9nm_queue_create(const X9nmDevice *dev, uint32_t *out_queue);
void x9nm_queue_destroy(const X9nmDevice *dev, uint32_t queue);

int32_t x9nm_event_create(const X9nmDevice *dev, uint32_t shared, uint32_t *out_event);
void x9nm_event_destroy(const X9nmDevice *dev, uint32_t event);
int32_t x9nm_event_value(const X9nmDevice *dev, uint32_t event, uint64_t *out_value);
int32_t x9nm_event_signal(const X9nmDevice *dev, uint32_t event, uint64_t value);

int32_t x9nm_batch_create(const X9nmDevice *dev, uint32_t queue, X9nmBatch **out);
void x9nm_batch_destroy(X9nmBatch *batch);
int32_t x9nm_batch_begin_pass(X9nmBatch *batch, uint16_t opcode);
int32_t x9nm_batch_barrier(X9nmBatch *batch, uint32_t before_stages, uint32_t after_stages);
int32_t x9nm_batch_use_resource(X9nmBatch *batch, X9nmResourceToken resource, uint32_t access, uint32_t stages);
int32_t x9nm_batch_add_range(X9nmBatch *batch, X9nmPhysRange range);
int32_t x9nm_batch_wait_event(X9nmBatch *batch, uint32_t event, uint64_t value);
int32_t x9nm_batch_signal_event(X9nmBatch *batch, uint32_t event, uint64_t value);
int32_t x9nm_batch_fence(X9nmBatch *batch, uint32_t fence_id, uint32_t update, uint32_t stages);
/* Consumes the batch whatever the outcome. */
int32_t x9nm_batch_commit(X9nmBatch *batch, X9nmFenceToken *out_fence);

uint32_t x9nm_fence_status(const X9nmDevice *dev, X9nmFenceToken fence);
/* timeout_ms 0 = device policy: 30 s, NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS clamped to 1..120 s. */
int32_t x9nm_fence_wait(const X9nmDevice *dev, X9nmFenceToken fence, uint64_t timeout_ms);

#ifdef __cplusplus
}
#endif
#endif
