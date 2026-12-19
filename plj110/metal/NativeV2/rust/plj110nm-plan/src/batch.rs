// SPDX-License-Identifier: MIT
//! CommandPlan arena. Encoders append fixed-size records into growable tables; nothing crosses the
//! FFI per draw. `finish` lays the tables out back to back after the header (8-byte aligned), fills
//! the offsets and CRC; `BatchView::parse` re-validates every offset before anything reads it.

use crate::PlanError;
use plj110nm_schema::*;

const HEADER: usize = core::mem::size_of::<PLJ110NmBatchHeader>();

#[derive(Default)]
pub struct BatchBuilder {
    commands: Vec<PLJ110NmCommand>,
    resources: Vec<PLJ110NmResourceDescriptor>,
    ranges: Vec<PLJ110NmPhysRange>,
    dependencies: Vec<PLJ110NmFenceDependency>,
    payload: Vec<u8>,
    pass_id: u32,
    flags: u32,
}

fn align8(v: usize) -> usize {
    (v + 7) & !7
}

impl BatchBuilder {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn command_count(&self) -> usize {
        self.commands.len()
    }

    pub fn is_empty(&self) -> bool {
        self.commands.is_empty()
    }

    /// Appends one command with its payload record.
    pub fn push<T: Pod>(&mut self, opcode: u16, payload: Option<&T>) -> Result<(), PlanError> {
        if self.commands.len() >= PLJ110NM_BATCH_MAX_COMMANDS as usize {
            return Err(PlanError::Exhausted("command table"));
        }
        let (offset, bytes) = match payload {
            Some(p) => {
                let at = align8(self.payload.len());
                self.payload.resize(at, 0);
                self.payload.extend_from_slice(as_bytes(p));
                (at as u32, core::mem::size_of::<T>() as u32)
            }
            None => (0, 0),
        };
        if self.payload.len() > PLJ110NM_BATCH_MAX_BYTES as usize / 2 {
            return Err(PlanError::Exhausted("payload arena"));
        }
        match opcode {
            plj110nm_opcode::BEGIN_RENDER_PASS | plj110nm_opcode::BEGIN_COMPUTE_PASS | plj110nm_opcode::BEGIN_BLIT_PASS => {
                self.pass_id = self.pass_id.checked_add(1).ok_or(PlanError::Exhausted("pass ids"))?;
            }
            plj110nm_opcode::PRESENT_DRAWABLE => self.flags |= plj110nm_batch_flags::HAS_PRESENT,
            _ => {}
        }
        // payload offsets are relative to the payload table; finish() rebases nothing, the reader adds payload_offset.
        self.commands.push(PLJ110NmCommand { opcode, flags: 0, payload_offset: offset, payload_bytes: bytes, pass_id: self.pass_id });
        Ok(())
    }

    /// Appends a command recorded by the frontend (objc/plj110nm_record.h): the payload bytes are copied
    /// 8-byte aligned and the recorder's pass_id is kept as recorded (it is not recounted here).
    pub fn push_recorded(&mut self, opcode: u16, flags: u16, pass_id: u32, payload: &[u8]) -> Result<(), PlanError> {
        if self.commands.len() >= PLJ110NM_BATCH_MAX_COMMANDS as usize {
            return Err(PlanError::Exhausted("command table"));
        }
        let (payload_offset, payload_bytes) = if payload.is_empty() {
            (0, 0)
        } else {
            let at = align8(self.payload.len());
            self.payload.resize(at, 0);
            self.payload.extend_from_slice(payload);
            (at as u32, payload.len() as u32)
        };
        if self.payload.len() > PLJ110NM_BATCH_MAX_BYTES as usize / 2 {
            return Err(PlanError::Exhausted("payload arena"));
        }
        if opcode == plj110nm_opcode::PRESENT_DRAWABLE {
            self.flags |= plj110nm_batch_flags::HAS_PRESENT;
        }
        self.commands.push(PLJ110NmCommand { opcode, flags, payload_offset, payload_bytes, pass_id });
        Ok(())
    }

    pub fn add_resource(&mut self, d: PLJ110NmResourceDescriptor) -> Result<u32, PlanError> {
        if d.token.id == 0 {
            return Err(PlanError::InvalidArgument("resource token id 0"));
        }
        if let Some(i) = self.resources.iter().position(|r| r.token == d.token) {
            return Ok(i as u32);
        }
        if self.resources.len() >= PLJ110NM_BATCH_MAX_RESOURCES as usize {
            return Err(PlanError::Exhausted("resource table"));
        }
        self.resources.push(d);
        Ok(self.resources.len() as u32 - 1)
    }

    /// Records a range for CPU cache maintenance, merging with an adjacent or overlapping range of the same BO and op.
    pub fn add_range(&mut self, r: PLJ110NmPhysRange) -> Result<(), PlanError> {
        if r.bytes == 0 || r.op == plj110nm_range_op::NONE || r.op > plj110nm_range_op::CLEAN_INVALIDATE {
            return Err(PlanError::InvalidArgument("range"));
        }
        let end = r.offset.checked_add(r.bytes).ok_or(PlanError::InvalidArgument("range overflow"))?;
        for e in &mut self.ranges {
            if e.bo_handle == r.bo_handle && e.op == r.op && r.offset <= e.offset + e.bytes && e.offset <= end {
                let lo = e.offset.min(r.offset);
                let hi = (e.offset + e.bytes).max(end);
                e.offset = lo;
                e.bytes = hi - lo;
                return Ok(());
            }
        }
        if self.ranges.len() >= PLJ110NM_BATCH_MAX_RANGES as usize {
            return Err(PlanError::Exhausted("range table"));
        }
        self.ranges.push(r);
        Ok(())
    }

    pub fn add_dependency(&mut self, d: PLJ110NmFenceDependency) -> Result<(), PlanError> {
        if self.dependencies.len() >= PLJ110NM_BATCH_MAX_DEPENDENCIES as usize {
            return Err(PlanError::Exhausted("dependency table"));
        }
        self.dependencies.push(d);
        Ok(())
    }

    pub fn set_flags(&mut self, flags: u32) {
        self.flags |= flags;
    }

    /// Serializes the batch. The builder is left empty for reuse (arena capacity is kept).
    pub fn finish(&mut self, batch_id: u64, address_space_generation: u64, queue_id: u32) -> Result<Vec<u8>, PlanError> {
        let mut at = align8(HEADER);
        let mut place = |count: usize, size: usize| -> Result<(u32, usize), PlanError> {
            let bytes = count.checked_mul(size).ok_or(PlanError::Exhausted("table size"))?;
            let off = at;
            at = align8(at.checked_add(bytes).ok_or(PlanError::Exhausted("batch size"))?);
            Ok((off as u32, bytes))
        };
        let (co, _) = place(self.commands.len(), core::mem::size_of::<PLJ110NmCommand>())?;
        let (ro, _) = place(self.resources.len(), core::mem::size_of::<PLJ110NmResourceDescriptor>())?;
        let (ra, _) = place(self.ranges.len(), core::mem::size_of::<PLJ110NmPhysRange>())?;
        let (de, _) = place(self.dependencies.len(), core::mem::size_of::<PLJ110NmFenceDependency>())?;
        let (po, pb) = place(self.payload.len(), 1)?;
        if at > PLJ110NM_BATCH_MAX_BYTES as usize {
            return Err(PlanError::Exhausted("batch exceeds PLJ110NM_BATCH_MAX_BYTES"));
        }
        for r in &mut self.resources {
            r.gpu_addr.address_space_generation = address_space_generation;
        }
        let mut out = vec![0u8; at];
        let header = PLJ110NmBatchHeader {
            magic: PLJ110NM_BATCH_MAGIC as u32,
            abi_major: PLJ110NM_COMMAND_BATCH_ABI_MAJOR as u16,
            abi_minor: PLJ110NM_COMMAND_BATCH_ABI_MINOR as u16,
            total_bytes: at as u32,
            checksum: 0,
            batch_id,
            address_space_generation,
            command_offset: co,
            command_count: self.commands.len() as u32,
            resource_offset: ro,
            resource_count: self.resources.len() as u32,
            range_offset: ra,
            range_count: self.ranges.len() as u32,
            dependency_offset: de,
            dependency_count: self.dependencies.len() as u32,
            payload_offset: po,
            payload_bytes: pb as u32,
            queue_id,
            flags: self.flags,
        };
        fn put<T: Pod>(out: &mut [u8], at: usize, items: &[T]) {
            let n = core::mem::size_of::<T>();
            for (i, v) in items.iter().enumerate() {
                out[at + i * n..at + (i + 1) * n].copy_from_slice(as_bytes(v));
            }
        }
        put(&mut out, 0, core::slice::from_ref(&header));
        put(&mut out, co as usize, &self.commands);
        put(&mut out, ro as usize, &self.resources);
        put(&mut out, ra as usize, &self.ranges);
        put(&mut out, de as usize, &self.dependencies);
        out[po as usize..po as usize + pb].copy_from_slice(&self.payload);
        let crc = crc32_update(0, &out);
        out[12..16].copy_from_slice(&crc.to_le_bytes());
        self.commands.clear();
        self.resources.clear();
        self.ranges.clear();
        self.dependencies.clear();
        self.payload.clear();
        self.pass_id = 0;
        self.flags = 0;
        Ok(out)
    }
}

enum BatchStorage<'a> {
    Wire(&'a [u8]),
    Recorded {
        cmds: &'a [PLJ110NmCommand],
        resources: &'a [PLJ110NmResourceToken],
        ranges: &'a [PLJ110NmPhysRange],
        deps: &'a [PLJ110NmFenceDependency],
        arena: &'a [u8],
    },
}

/// A validated, read-only view of a serialized or directly-recorded batch.
pub struct BatchView<'a> {
    storage: BatchStorage<'a>,
    pub header: PLJ110NmBatchHeader,
}

impl<'a> BatchView<'a> {
    /// Zero-copy validated view over already-recorded slices (skips wire serialization and CRC32).
    pub fn from_recorded(
        batch_id: u64,
        address_space_generation: u64,
        queue_id: u32,
        mut flags: u32,
        cmds: &'a [PLJ110NmCommand],
        resources: &'a [PLJ110NmResourceToken],
        ranges: &'a [PLJ110NmPhysRange],
        deps: &'a [PLJ110NmFenceDependency],
        arena: &'a [u8],
    ) -> Result<Self, PlanError> {
        if cmds.len() as u64 > PLJ110NM_BATCH_MAX_COMMANDS
            || resources.len() as u64 > PLJ110NM_BATCH_MAX_RESOURCES
            || ranges.len() as u64 > PLJ110NM_BATCH_MAX_RANGES
            || deps.len() as u64 > PLJ110NM_BATCH_MAX_DEPENDENCIES
            || arena.len() as u64 > PLJ110NM_BATCH_MAX_BYTES / 2
        {
            return Err(PlanError::Exhausted("recorded batch exceeds limits"));
        }
        let mut total_payload = 0usize;
        for c in cmds {
            let end = (c.payload_offset as u64).checked_add(c.payload_bytes as u64).ok_or(PlanError::Malformed("payload overflow"))?;
            if end > arena.len() as u64 || (c.payload_bytes != 0 && c.payload_offset % 8 != 0) {
                return Err(PlanError::Malformed("recorder: command payload outside the arena or misaligned"));
            }
            if c.opcode == plj110nm_opcode::PRESENT_DRAWABLE {
                flags |= plj110nm_batch_flags::HAS_PRESENT;
            }
            total_payload = total_payload.max(end as usize);
        }
        for t in resources {
            if t.id == 0 {
                return Err(PlanError::InvalidArgument("resource token id 0"));
            }
        }
        let header = PLJ110NmBatchHeader {
            magic: PLJ110NM_BATCH_MAGIC as u32,
            abi_major: PLJ110NM_COMMAND_BATCH_ABI_MAJOR as u16,
            abi_minor: PLJ110NM_COMMAND_BATCH_ABI_MINOR as u16,
            total_bytes: (HEADER
                + cmds.len() * core::mem::size_of::<PLJ110NmCommand>()
                + resources.len() * core::mem::size_of::<PLJ110NmResourceDescriptor>()
                + ranges.len() * core::mem::size_of::<PLJ110NmPhysRange>()
                + deps.len() * core::mem::size_of::<PLJ110NmFenceDependency>()
                + total_payload) as u32,
            checksum: 0,
            batch_id,
            address_space_generation,
            command_offset: 0,
            command_count: cmds.len() as u32,
            resource_offset: 0,
            resource_count: resources.len() as u32,
            range_offset: 0,
            range_count: ranges.len() as u32,
            dependency_offset: 0,
            dependency_count: deps.len() as u32,
            payload_offset: 0,
            payload_bytes: arena.len() as u32,
            queue_id,
            flags,
        };
        Ok(Self {
            storage: BatchStorage::Recorded { cmds, resources, ranges, deps, arena },
            header,
        })
    }

    pub fn parse(bytes: &'a [u8]) -> Result<Self, PlanError> {
        let h: PLJ110NmBatchHeader = read_at(bytes, 0).ok_or(PlanError::Malformed("short header"))?;
        if h.magic != PLJ110NM_BATCH_MAGIC as u32 {
            return Err(PlanError::Malformed("magic"));
        }
        if u32::from(h.abi_major) != PLJ110NM_COMMAND_BATCH_ABI_MAJOR || u32::from(h.abi_minor) > PLJ110NM_COMMAND_BATCH_ABI_MINOR {
            return Err(PlanError::Malformed("abi version"));
        }
        if h.total_bytes as usize != bytes.len() || h.total_bytes as u64 > PLJ110NM_BATCH_MAX_BYTES {
            return Err(PlanError::Malformed("total_bytes"));
        }
        let crc = crc32_update(crc32_update(crc32_update(0, &bytes[..12]), &[0u8; 4]), &bytes[16..]);
        if crc != h.checksum {
            return Err(PlanError::Malformed("checksum"));
        }
        let table = |off: u32, count: u32, size: usize, max: u64| -> Result<(), PlanError> {
            if u64::from(count) > max {
                return Err(PlanError::Malformed("table count"));
            }
            let len = (count as usize).checked_mul(size).ok_or(PlanError::Malformed("table overflow"))?;
            let end = (off as usize).checked_add(len).ok_or(PlanError::Malformed("table overflow"))?;
            if (off as usize) < HEADER && count != 0 || end > bytes.len() {
                return Err(PlanError::Malformed("table out of range"));
            }
            Ok(())
        };
        table(h.command_offset, h.command_count, core::mem::size_of::<PLJ110NmCommand>(), PLJ110NM_BATCH_MAX_COMMANDS)?;
        table(h.resource_offset, h.resource_count, core::mem::size_of::<PLJ110NmResourceDescriptor>(), PLJ110NM_BATCH_MAX_RESOURCES)?;
        table(h.range_offset, h.range_count, core::mem::size_of::<PLJ110NmPhysRange>(), PLJ110NM_BATCH_MAX_RANGES)?;
        table(h.dependency_offset, h.dependency_count, core::mem::size_of::<PLJ110NmFenceDependency>(), PLJ110NM_BATCH_MAX_DEPENDENCIES)?;
        table(h.payload_offset, h.payload_bytes, 1, PLJ110NM_BATCH_MAX_BYTES)?;
        let v = Self { storage: BatchStorage::Wire(bytes), header: h };
        for i in 0..h.command_count {
            let c = v.command(i).ok_or(PlanError::Malformed("command"))?;
            let end = (c.payload_offset as u64) + (c.payload_bytes as u64);
            if end > u64::from(h.payload_bytes) {
                return Err(PlanError::Malformed("payload out of range"));
            }
        }
        for i in 0..h.resource_count {
            let r = v.resource(i).ok_or(PlanError::Malformed("resource"))?;
            if r.token.id == 0 || r.gpu_addr.address_space_generation != h.address_space_generation {
                return Err(PlanError::Malformed("resource generation"));
            }
        }
        Ok(v)
    }

    fn item<T: Pod>(bytes: &[u8], off: u32, count: u32, i: u32) -> Option<T> {
        if i >= count {
            return None;
        }
        read_at(bytes, off as usize + i as usize * core::mem::size_of::<T>())
    }

    pub fn command(&self, i: u32) -> Option<PLJ110NmCommand> {
        match self.storage {
            BatchStorage::Wire(bytes) => Self::item(bytes, self.header.command_offset, self.header.command_count, i),
            BatchStorage::Recorded { cmds, .. } => cmds.get(i as usize).copied(),
        }
    }
    pub fn resource(&self, i: u32) -> Option<PLJ110NmResourceDescriptor> {
        match self.storage {
            BatchStorage::Wire(bytes) => Self::item(bytes, self.header.resource_offset, self.header.resource_count, i),
            BatchStorage::Recorded { resources, .. } => resources.get(i as usize).map(|&token| {
                let mut d = PLJ110NmResourceDescriptor { token, ..Default::default() };
                d.gpu_addr.address_space_generation = self.header.address_space_generation;
                d
            }),
        }
    }
    pub fn range(&self, i: u32) -> Option<PLJ110NmPhysRange> {
        match self.storage {
            BatchStorage::Wire(bytes) => Self::item(bytes, self.header.range_offset, self.header.range_count, i),
            BatchStorage::Recorded { ranges, .. } => ranges.get(i as usize).copied(),
        }
    }
    pub fn dependency(&self, i: u32) -> Option<PLJ110NmFenceDependency> {
        match self.storage {
            BatchStorage::Wire(bytes) => Self::item(bytes, self.header.dependency_offset, self.header.dependency_count, i),
            BatchStorage::Recorded { deps, .. } => deps.get(i as usize).copied(),
        }
    }

    /// The raw payload bytes of a command (variable-length records such as SET_BINDINGS with a BYTES tail).
    pub fn payload_bytes(&self, c: &PLJ110NmCommand) -> Result<&'a [u8], PlanError> {
        match self.storage {
            BatchStorage::Wire(bytes) => {
                let start = self.header.payload_offset as usize + c.payload_offset as usize;
                bytes.get(start..start + c.payload_bytes as usize).ok_or(PlanError::Malformed("payload"))
            }
            BatchStorage::Recorded { arena, .. } => {
                let start = c.payload_offset as usize;
                arena.get(start..start + c.payload_bytes as usize).ok_or(PlanError::Malformed("payload"))
            }
        }
    }

    /// The leading record of a variable-length payload (SET_BINDINGS: the record, then the BYTES tail).
    pub fn payload_prefix<T: Pod>(&self, c: &PLJ110NmCommand) -> Result<T, PlanError> {
        if (c.payload_bytes as usize) < core::mem::size_of::<T>() {
            return Err(PlanError::Malformed("payload size"));
        }
        match self.storage {
            BatchStorage::Wire(bytes) => read_at(bytes, self.header.payload_offset as usize + c.payload_offset as usize).ok_or(PlanError::Malformed("payload")),
            BatchStorage::Recorded { arena, .. } => read_at(arena, c.payload_offset as usize).ok_or(PlanError::Malformed("payload")),
        }
    }

    /// The payload record of a command, refusing a size mismatch.
    pub fn payload<T: Pod>(&self, c: &PLJ110NmCommand) -> Result<T, PlanError> {
        if c.payload_bytes as usize != core::mem::size_of::<T>() {
            return Err(PlanError::Malformed("payload size"));
        }
        match self.storage {
            BatchStorage::Wire(bytes) => read_at(bytes, self.header.payload_offset as usize + c.payload_offset as usize).ok_or(PlanError::Malformed("payload")),
            BatchStorage::Recorded { arena, .. } => read_at(arena, c.payload_offset as usize).ok_or(PlanError::Malformed("payload")),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tok(id: u64) -> PLJ110NmResourceToken {
        PLJ110NmResourceToken { id, generation: 1, kind: plj110nm_resource_kind::BUFFER, flags: 0 }
    }

    #[test]
    fn roundtrip_and_validation() {
        let mut b = BatchBuilder::new();
        b.push(plj110nm_opcode::BARRIER, Some(&PLJ110NmBarrierPayload { before_stages: 8, after_stages: 2 })).unwrap();
        b.push::<PLJ110NmBarrierPayload>(plj110nm_opcode::NOP, None).unwrap();
        b.add_resource(PLJ110NmResourceDescriptor { token: tok(7), ..Default::default() }).unwrap();
        b.add_range(PLJ110NmPhysRange { bo_handle: 3, op: plj110nm_range_op::CLEAN, offset: 0, bytes: 256 }).unwrap();
        b.add_range(PLJ110NmPhysRange { bo_handle: 3, op: plj110nm_range_op::CLEAN, offset: 256, bytes: 256 }).unwrap();
        let bytes = b.finish(9, 42, 1).unwrap();
        let v = BatchView::parse(&bytes).unwrap();
        assert_eq!(v.header.command_count, 2);
        assert_eq!(v.header.range_count, 1, "adjacent ranges merge");
        assert_eq!(v.range(0).unwrap().bytes, 512);
        assert_eq!(v.resource(0).unwrap().gpu_addr.address_space_generation, 42);
        let c = v.command(0).unwrap();
        assert_eq!(v.payload::<PLJ110NmBarrierPayload>(&c).unwrap().before_stages, 8);
        assert!(v.payload::<PLJ110NmFencePayload>(&c).is_err(), "size mismatch refused");
        assert!(b.is_empty(), "builder reset for reuse");
    }

    #[test]
    fn corruption_is_refused() {
        let mut b = BatchBuilder::new();
        b.push(plj110nm_opcode::BARRIER, Some(&PLJ110NmBarrierPayload::default())).unwrap();
        let good = b.finish(1, 1, 0).unwrap();
        let mut bad = good.clone();
        let last = bad.len() - 1;
        bad[last] ^= 0xff;
        assert_eq!(BatchView::parse(&bad).err(), Some(PlanError::Malformed("checksum")));
        assert!(BatchView::parse(&good[..good.len() - 8]).is_err());
        let mut wrong = good.clone();
        wrong[0] = 0;
        assert_eq!(BatchView::parse(&wrong).err(), Some(PlanError::Malformed("magic")));
    }

    #[test]
    fn duplicate_resources_share_an_index() {
        let mut b = BatchBuilder::new();
        let a = b.add_resource(PLJ110NmResourceDescriptor { token: tok(5), ..Default::default() }).unwrap();
        let c = b.add_resource(PLJ110NmResourceDescriptor { token: tok(5), ..Default::default() }).unwrap();
        assert_eq!(a, c);
        assert!(b.add_resource(PLJ110NmResourceDescriptor::default()).is_err());
    }
}
