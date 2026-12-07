/* SPDX-License-Identifier: MIT */
/* SweetX9Render ABI v2 operations 15..20 (records: X9RenderABIv2.h, generated from
 * x9/metal/NativeV2/schema/rpc_protocol.schema). Included inside SweetX9RenderUserClient;
 * called from operation() with context->lock held. v1 operations 0..14 are unchanged and the
 * legacy PanVK line never calls these selectors.
 *
 * Phase 2 (this file):
 *  - QUERY_CAPS2: what the v2 kernel provides. Fields of later phases report 0 until they land
 *    group_mode: 1 = group lease (x9_group_lease), 0 = held CSG model; tiler_heap_global_limit is the
 *    engine's x9_tiler_heap_mb limit on the declared heaps of all live groups (0 = no limit); no SubmitPlan
 *    ranges/dependencies yet.
 *  - IMPORT_IOSURFACE_ROOT: the IOSurface root BO. Only a surface the CALLING task has mapped
 *    (sweet_surface_task_mapping) can be imported; the import is the exact whole client mapping and
 *    runs the unchanged ImportHost path (budget, headroom, wiring, x9lc seed link), then reports the
 *    surface seed. Wrapped / scan-out / write-combined surfaces are not in the mapping table:
 *    kIOReturnUnsupported, and the frontend keeps its ImportHost + shadow path.
 *  - RESIDENCY_COMMIT: validates every handle of the set delta against this context. Every mapped
 *    BO of this kernel is resident (no GPU paging), so commit pins nothing extra; the generation is
 *    echoed for the frontend's set bookkeeping.
 *  - FENCE_TIMELINE QUERY: completed submission of this context plus a GPU timestamp.
 *  - SUBMIT_PLAN (handled in externalMethod, outside the context lock, via submit_plan_prepare):
 *    the plan's CLEAN / CLEAN_INVALIDATE ranges become x9dc deferred clean records
 *    (render_engine->cache_defer) and the streams become an unchanged v1 submission routed to
 *    SubmitAsync when available, else the synchronous Submit. The kernel's existing per-job cache
 *    walk still runs for everything else, so a plan gets the listed maintenance plus the
 *    conservative walk: more maintenance than listed, never less. No dependencies (max 0); the
 *    context's single timeline is the submission sequence (timeline_id 0, value 0 or == id).
 *    Output: the v1 X9RenderCompletion of the inner submission.
 * ALLOC_SCANOUT (Phase 5): kIOReturnUnsupported until it lands. */
#ifndef X9_RENDER_V2_INC
#define X9_RENDER_V2_INC 1
#endif

 /* Kernel mirror of X9nmPhysRange (resource_contract.schema). */
 struct X9RenderPlanRange { uint32_t handle,op; uint64_t offset,bytes; };
 static_assert(sizeof(X9RenderPlanRange)==24,"X9nmPhysRange layout");
 static constexpr uint32_t render_v2_max_ranges=4096;
 /* SUBMIT_PLAN, part 1: validate the plan, queue its clean ranges, build the v1 submission. No
  * lock needed: cache_defer only appends to the engine's per-context list under its leaf lock,
  * and the v1 path re-validates the submission (stream mappings, sequence) under its own locks. */
 IOReturn submit_plan_prepare(IOExternalMethodArguments *a,X9RenderSubmission *out) {
  if(a->structureInputSize!=sizeof(X9RenderSubmitPlan)||a->structureOutputSize!=sizeof(X9RenderCompletion))return kIOReturnBadArgument;
  X9RenderSubmitPlan p;memcpy(&p,a->structureInput,sizeof(p));
  if(p.abi!=X9_RENDER_ABI_V2||p.flags||!p.group||!p.stream_count||p.stream_count>X9_RENDER_MAX_STREAMS||!p.submission_id||
     p.dependency_count||p.dependency_table||p.timeline_id||(p.timeline_value&&p.timeline_value!=p.submission_id)||
     p.range_count>render_v2_max_ranges||(p.range_count&&!p.range_table)||(!p.range_count&&p.range_table))return kIOReturnBadArgument;
  X9RenderPlanRange chunk[32];
  for(uint32_t done=0;done<p.range_count;) {
   const uint32_t n=p.range_count-done<32?p.range_count-done:32;
   if(render_v2_copyin(p.range_table+(uint64_t)done*sizeof(X9RenderPlanRange),chunk,n*sizeof(X9RenderPlanRange)))return kIOReturnBadArgument;
   for(uint32_t i=0;i<n;i++) {
    const auto &r=chunk[i];
    if(!r.op||r.op>3||!r.handle||!r.bytes)return kIOReturnBadArgument;
    if(!(r.op&1u))continue;              /* INVALIDATE only: the post-job walk covers GPU writes */
    if(!render_engine->cache_defer)continue;   /* no x9dc: the pre-job walk covers it */
    X9RenderCacheRequest q={X9_RENDER_ABI,r.handle,X9RenderClean|X9RenderDefer,0,r.offset,r.bytes};
    IOReturn kr=render_engine->cache_defer(context,&q);
    if(kr==kIOReturnBadArgument)return kr;  /* misaligned range: the client's plan is wrong */
   }
   done+=n;
  }
  bzero(out,sizeof(*out));
  out->abi=X9_RENDER_ABI;out->group=p.group;out->stream_count=p.stream_count;out->submission_id=p.submission_id;
  for(uint32_t i=0;i<p.stream_count;i++)out->streams[i]={p.streams[i].index,0,p.streams[i].gpu_address,p.streams[i].bytes};
  return kIOReturnSuccess;
 }

 IOReturn operation_v2(uint32_t selector,IOExternalMethodArguments *a) {
  if(selector==X9_RENDER_OPERATION_V2_QUERY_CAPS2) {
   X9RenderCaps2 caps2;bzero(&caps2,sizeof(caps2));
   X9RenderCaps caps;
   if(a->structureInputSize||a->structureOutputSize!=sizeof(caps2))return kIOReturnBadArgument;
   if(!render_caps_ready(&caps))return kIOReturnNotReady;
   caps2.abi=X9_RENDER_ABI_V2;caps2.bytes=sizeof(caps2);
   caps2.streams_per_group=X9_RENDER_MAX_STREAMS;
   caps2.tiler_features=caps.tiler_features;caps2.afbc_features=caps.afbc_features;
   caps2.afbc_scanout=0;          /* not confirmed for the display path (Phase 5) */
   caps2.group_mode=sweet_x9_render_group_mode();
   caps2.tiler_heap_global_limit=sweet_x9_render_tiler_heap_limit();
   caps2.timeline_count=1;        /* one submission timeline per context */
   caps2.residency_sets=1;        /* RESIDENCY_COMMIT validates; nothing pages */
   caps2.max_ranges=render_v2_max_ranges;caps2.max_dependencies=0;
   memcpy(a->structureOutput,&caps2,sizeof(caps2));
   return kIOReturnSuccess;
  }
  if(selector==X9_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT) {
   if(a->structureInputSize!=sizeof(X9RenderIOSurfaceRootRequest)||a->structureOutputSize!=sizeof(X9RenderIOSurfaceRoot))return kIOReturnBadArgument;
   X9RenderIOSurfaceRootRequest q;memcpy(&q,a->structureInput,sizeof(q));
   if(q.abi!=X9_RENDER_ABI_V2||!q.surface_id||q.plane||q.flags)return kIOReturnBadArgument;
   uint64_t base=0,length=0;
   if(!sweet_surface_task_mapping(context->owner,q.surface_id,&base,&length))return kIOReturnUnsupported;
   if((base&16383)||(length&16383)||!length||length>X9_RENDER_BUFFER_LIMIT)return kIOReturnUnsupported;
   X9RenderAllocation alloc={X9_RENDER_ABI,X9RenderGPURead|X9RenderGPUWrite,length,base};
   X9RenderBuffer buf;bzero(&buf,sizeof(buf));
   IOExternalMethodArguments inner=*a;
   inner.structureInput=&alloc;inner.structureInputSize=sizeof(alloc);
   inner.structureOutput=&buf;inner.structureOutputSize=sizeof(buf);
   IOReturn kr=operation(X9RenderImportHost,&inner);
   if(kr!=kIOReturnSuccess)return kr;
   uint32_t seed=0;sweet_surface_gpu_needs_clean(q.surface_id,&seed);
   X9RenderIOSurfaceRoot reply;bzero(&reply,sizeof(reply));
   reply.abi=X9_RENDER_ABI_V2;reply.handle=buf.handle;reply.seed=seed;reply.scanout_eligible=0;
   reply.offset=0;reply.bytes=length;reply.stride_bytes=0;reply.shadow_required=0;
   memcpy(a->structureOutput,&reply,sizeof(reply));
   return kIOReturnSuccess;
  }
  if(selector==X9_RENDER_OPERATION_V2_RESIDENCY_COMMIT) {
   if(a->structureInputSize!=sizeof(X9RenderResidencyCommit)||a->structureOutputSize)return kIOReturnBadArgument;
   X9RenderResidencyCommit q;memcpy(&q,a->structureInput,sizeof(q));
   if(q.abi!=X9_RENDER_ABI_V2||q.add_count>X9_RENDER_KERNEL_MAPPINGS||q.remove_count>X9_RENDER_KERNEL_MAPPINGS||
      (q.add_count&&!q.add_handles)||(q.remove_count&&!q.remove_handles))return kIOReturnBadArgument;
   const uint32_t counts[2]={q.add_count,q.remove_count};const uint64_t tables[2]={q.add_handles,q.remove_handles};
   uint32_t chunk[64];
   for(unsigned t=0;t<2;t++)for(uint32_t done=0;done<counts[t];) {
    uint32_t n=counts[t]-done;if(n>64)n=64;
    if(render_v2_copyin(tables[t]+(uint64_t)done*4,chunk,n*4))return kIOReturnBadArgument;
    for(uint32_t i=0;i<n;i++)if(!resource(chunk[i]))return kIOReturnBadArgument;
    done+=n;
   }
   return kIOReturnSuccess;
  }
  if(selector==X9_RENDER_OPERATION_V2_FENCE_TIMELINE) {
   if(a->structureInputSize!=sizeof(X9RenderTimelineRequest)||a->structureOutputSize!=sizeof(X9RenderTimelineReply))return kIOReturnBadArgument;
   X9RenderTimelineRequest q;memcpy(&q,a->structureInput,sizeof(q));
   if(q.abi!=X9_RENDER_ABI_V2||q.op!=X9_RENDER_TIMELINE_OP_QUERY||q.timeline_id)return kIOReturnUnsupported;
   X9RenderTimelineReply reply;bzero(&reply,sizeof(reply));
   reply.abi=X9_RENDER_ABI_V2;reply.status=0;reply.timeline_id=0;
   reply.completed_value=__atomic_load_n(&context->completed_submission,__ATOMIC_ACQUIRE);
   if(render_engine->timestamp)render_engine->timestamp(&reply.gpu_timestamp);
   memcpy(a->structureOutput,&reply,sizeof(reply));
   return kIOReturnSuccess;
  }
  return kIOReturnUnsupported;
 }
