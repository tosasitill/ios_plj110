/* SPDX-License-Identifier: MIT */
#pragma once
#include "PLJ110RenderKernel.h"
/* AArch64 4-KiB GPU tables backed by prepared 16-KiB XNU allocations.
 * The engine must detach the AS and confirm cache/TLB completion before edits
 * or destruction. Binding and detaching hardware remain engine operations. */
struct PLJ110RenderPageTable;
PLJ110RenderPageTable *plj110_render_vm_create();
IOReturn plj110_render_vm_map(PLJ110RenderPageTable *,const PLJ110RenderVMEntry *);
IOReturn plj110_render_vm_unmap(PLJ110RenderPageTable *,const PLJ110RenderVMEntry *);
uint64_t plj110_render_vm_publish(PLJ110RenderPageTable *);
IOReturn plj110_render_vm_map_live(PLJ110RenderPageTable *,const PLJ110RenderVMEntry *);
IOReturn plj110_render_vm_unmap_live(PLJ110RenderPageTable *,const PLJ110RenderVMEntry *);
uint64_t plj110_render_vm_publish_live(PLJ110RenderPageTable *);
void plj110_render_vm_mark_detached(PLJ110RenderPageTable *);
bool plj110_render_vm_destroy(PLJ110RenderPageTable *);
/* Tables still available to this address space (table_limit minus the live
 * ones). Read-only; the caller holds the context lock that serializes map. */
unsigned plj110_render_vm_tables_free(const PLJ110RenderPageTable *);

/* Kernel-owned ring/body/fence mappings below the user VA window. Never
 * reachable through user-client Map: resource.handle must be0 and executable
 * mappings are forbidden. Owner retains descriptor until confirmed detach. */
IOReturn plj110_render_vm_map_kernel(PLJ110RenderPageTable *,const PLJ110RenderVMEntry *);
IOReturn plj110_render_vm_unmap_kernel(PLJ110RenderPageTable *,const PLJ110RenderVMEntry *);
