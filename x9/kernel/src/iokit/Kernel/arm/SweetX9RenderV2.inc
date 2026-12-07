/* SPDX-License-Identifier: MIT */
/* SweetX9Render ABI v2 operations 15..20 (records: X9RenderABIv2.h, generated from
 * x9/metal/NativeV2/schema/rpc_protocol.schema). Included inside SweetX9RenderUserClient;
 * called from operation() with context->lock held. v1 operations 0..14 are unchanged and the
 * legacy PanVK line never calls these selectors.
 *
 * Phase 2 (this file):
 *  - QUERY_CAPS2: what the v2 kernel provides. Fields of later phases report 0 until they land
 *    (group_mode 0 = held CSG model, no global tiler limit, no SubmitPlan ranges/dependencies).
 *  - IMPORT_IOSURFACE_ROOT: the IOSurface root BO. Only a surface the CALLING task has mapped
 *    (sweet_surface_task_mapping) can be imported; the import is the exact whole client mapping and
 *    runs the unchanged ImportHost path (budget, headroom, wiring, x9lc seed link), then reports the
 *    surface seed. Wrapped / scan-out / write-combined surfaces are not in the mapping table:
 *    kIOReturnUnsupported, and the frontend keeps its ImportHost + shadow path.
 *  - RESIDENCY_COMMIT: validates every handle of the set delta against this context. Every mapped
 *    BO of this kernel is resident (no GPU paging), so commit pins nothing extra; the generation is
 *    echoed for the frontend's set bookkeeping.
 *  - FENCE_TIMELINE QUERY: completed submission of this context plus a GPU timestamp.
 * SUBMIT_PLAN (Phase 4) and ALLOC_SCANOUT (Phase 5): kIOReturnUnsupported until they land. */
#ifndef X9_RENDER_V2_INC
#define X9_RENDER_V2_INC 1
#endif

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
   caps2.group_mode=0;            /* held CSG model; lease model is Phase 4 */
   caps2.timeline_count=1;        /* one submission timeline per context */
   caps2.residency_sets=1;        /* RESIDENCY_COMMIT validates; nothing pages */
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
