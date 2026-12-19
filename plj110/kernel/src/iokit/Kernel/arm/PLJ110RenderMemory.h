/* SPDX-License-Identifier: MIT */
#pragma once
#include "PLJ110RenderPageTable.h"
/* Engine building blocks. Caller holds context->lock and the shared hardware
 * owner lock. These do not boot MCU, claim MMIO, or advertise render readiness. */
IOReturn plj110_render_memory_open(PLJ110RenderContext *);
bool plj110_render_memory_close(PLJ110RenderContext *);
IOReturn plj110_render_memory_map(PLJ110RenderContext *,const PLJ110RenderVMEntry *);
IOReturn plj110_render_memory_unmap(PLJ110RenderContext *,const PLJ110RenderVMEntry *);
IOReturn plj110_render_memory_cache(PLJ110RenderContext *,PLJ110RenderResource *,const PLJ110RenderCacheRequest *);
uint64_t plj110_render_memory_publish(PLJ110RenderContext *);
void plj110_render_memory_detached(PLJ110RenderContext *);
IOReturn plj110_render_memory_reassert_wc(PLJ110RenderContext *,uint64_t *,uint64_t *);

/* Kernel-only batch. No user pointer or access declaration is accepted here.
 * Each span belongs to one retained resource, sorted and disjoint. */
struct PLJ110RenderCacheSpan { uint64_t begin,end; unsigned resource; };
IOReturn plj110_render_memory_cache_spans(PLJ110RenderContext *,PLJ110RenderResource *,
 const PLJ110RenderCacheSpan *,unsigned,uint32_t,uint64_t *);

/* H2 coherency probe (log only, opt-in plj110_coh_probe=1): compare plain cached
 * loads of one atom-aligned PLJ110_RENDER_CACHE_ATOM range against the same loads
 * repeated after a CIVAC of that atom. Counts matching/stale qwords into
 * *match/*mismatch. Returns false when the atom cannot be addressed (the
 * caller counts nothing either way). Never skips maintenance: the sampled
 * atom leaves CIVAC-maintained exactly as the non-coherent path leaves it. */
bool plj110_render_memory_coherency_sample(PLJ110RenderResource *,uint64_t,uint64_t *,uint64_t *);

/* H2 step b: choose which atoms of a written range the probe samples.
 * Step a only ever looked at the first and last atom, so interior
 * staleness was invisible and the same two atoms were re-measured every
 * job. Here the caller passes a rotation cursor it advances per sampled
 * resource: the picks are base points (k*atoms)/max_atoms, each shifted
 * by the same rotation modulo atoms, so they stay distinct, and over a
 * full rotation every atom of the range is picked equally often. Pure
 * arithmetic on purpose: host-tested in plj110/tools/test_plj110_coh_pick.py. */
static inline unsigned plj110_render_coh_pick_atoms(uint64_t atoms,uint64_t rotation,
 unsigned max_atoms,uint64_t *out) {
 if(!out||!atoms||!max_atoms)return 0;
 if(atoms<=max_atoms) {
  unsigned n=0;
  for(uint64_t i=0;i<atoms;i++)out[n++]=i;
  return n;
 }
 const uint64_t shift=rotation%atoms;
 unsigned n=0;
 for(unsigned k=0;k<max_atoms;k++)out[n++]=((uint64_t)k*atoms/max_atoms+shift)%atoms;
 return n;
}
