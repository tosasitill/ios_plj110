/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>
/* Snapshot of the already cache-invalidated CSF shared firmware interface.
 * Offsets are checked against the mapped 64KiB shared image. This parser
 * performs no MMIO and does not claim ownership of a firmware group. */
#define PLJ110_CSF_SHARED_BASE 0x04000000u
#define PLJ110_CSF_SHARED_BYTES 0x10000u
#define PLJ110_CSF_MAX_STREAMS 3u
struct PLJ110CSFInterfaceRange { uint32_t va,bytes; };
struct PLJ110CSFStreamInterface { uint32_t features,input,output; };
struct PLJ110CSFGroupInterface {
 uint32_t global_version,global_input,global_output,group_index,group_input,group_output;
 uint32_t suspend_bytes,features,stream_count;
 struct PLJ110CSFStreamInterface streams[PLJ110_CSF_MAX_STREAMS];
};
bool plj110_csf_parse_group(const void *snapshot,uint32_t bytes,uint32_t group_index,
 uint32_t streams,struct PLJ110CSFGroupInterface *out);
