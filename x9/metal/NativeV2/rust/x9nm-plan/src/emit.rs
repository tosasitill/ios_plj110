// SPDX-License-Identifier: MIT
//! Lowering of a validated batch to one CSF user stream and its cache-maintenance ranges.
//!
//! Phase 1 lowers the synchronisation subset: NOP, BARRIER, USE_RESOURCE, WAIT/SIGNAL fence and
//! pass brackets. On CSF those need no GPU instruction of their own inside one stream (the kernel
//! wraps every user stream with CALL + WAIT(all) + SYNC_SET64 of the submission fence, see
//! SweetX9RenderEngine.inc), so an empty or sync-only batch becomes a one-NOP stream that still
//! travels the real submission and completion path. Draw, dispatch and blit opcodes need compiled
//! Mali shaders (Phase 3/4) and are refused for the whole batch, never dropped.

use crate::batch::BatchView;
use crate::csf::{self, StreamWriter};
use crate::PlanError;
use x9nm_schema::*;

pub struct Emitted {
    pub stream: StreamWriter,
    pub ranges: Vec<X9nmPhysRange>,
    pub event_waits: Vec<X9nmFenceDependency>,
    pub event_signals: Vec<X9nmFenceDependency>,
    pub subqueue: u32,
}

pub fn emit(batch: &BatchView<'_>) -> Result<Emitted, PlanError> {
    let mut out = Emitted { stream: StreamWriter::new(), ranges: Vec::new(), event_waits: Vec::new(), event_signals: Vec::new(), subqueue: csf::SUBQUEUE_COMPUTE };
    for i in 0..batch.header.command_count {
        let c = batch.command(i).ok_or(PlanError::Malformed("command"))?;
        match c.opcode {
            x9nm_opcode::NOP
            | x9nm_opcode::BEGIN_COMPUTE_PASS
            | x9nm_opcode::END_COMPUTE_PASS
            | x9nm_opcode::BEGIN_BLIT_PASS
            | x9nm_opcode::END_BLIT_PASS => {}
            x9nm_opcode::BARRIER => {
                let _: X9nmBarrierPayload = batch.payload(&c)?;
            }
            x9nm_opcode::USE_RESOURCE => {
                let _: X9nmUseResourcePayload = batch.payload(&c)?;
            }
            x9nm_opcode::WAIT_FENCE | x9nm_opcode::SIGNAL_FENCE => {
                let p: X9nmFencePayload = batch.payload(&c)?;
                match p.dependency.op_kind {
                    x9nm_fence_op_kind::EVENT_WAIT | x9nm_fence_op_kind::WAIT => out.event_waits.push(p.dependency),
                    x9nm_fence_op_kind::EVENT_SIGNAL | x9nm_fence_op_kind::SIGNAL => out.event_signals.push(p.dependency),
                    // MTLFence update/wait inside one queue: satisfied by in-order CSF execution plus the
                    // kernel's WAIT(all) between submissions.
                    x9nm_fence_op_kind::FENCE_UPDATE | x9nm_fence_op_kind::FENCE_WAIT | x9nm_fence_op_kind::MEMORY_BARRIER => {}
                    _ => return Err(PlanError::Malformed("fence op kind")),
                }
            }
            _ => return Err(PlanError::Unsupported("opcode needs the Phase 3/4 Mali shader path")),
        }
    }
    for i in 0..batch.header.range_count {
        out.ranges.push(batch.range(i).ok_or(PlanError::Malformed("range"))?);
    }
    if out.stream.is_empty() {
        out.stream.push(csf::nop());
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::batch::BatchBuilder;

    #[test]
    fn sync_only_batch_is_one_nop() {
        let mut b = BatchBuilder::new();
        b.push(x9nm_opcode::BARRIER, Some(&X9nmBarrierPayload::default())).unwrap();
        let dep = X9nmFenceDependency { op_kind: x9nm_fence_op_kind::EVENT_SIGNAL, ..Default::default() };
        b.push(x9nm_opcode::SIGNAL_FENCE, Some(&X9nmFencePayload { dependency: dep })).unwrap();
        let bytes = b.finish(1, 1, 0).unwrap();
        let e = emit(&BatchView::parse(&bytes).unwrap()).unwrap();
        assert_eq!(e.stream.words(), &[0]);
        assert_eq!(e.event_signals.len(), 1);
    }

    #[test]
    fn draws_are_refused_whole() {
        let mut b = BatchBuilder::new();
        b.push::<X9nmBarrierPayload>(x9nm_opcode::DRAW, None).unwrap();
        let bytes = b.finish(1, 1, 0).unwrap();
        assert!(matches!(emit(&BatchView::parse(&bytes).unwrap()), Err(PlanError::Unsupported(_))));
    }
}
