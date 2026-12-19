// SPDX-License-Identifier: MIT
//! CSF command-stream instruction words. The encodings are bit-identical to the kernel's
//! `plj110/kernel/src/iokit/Kernel/arm/plj110_render_cs.inc` (checked by the tests below), so the
//! user stream and the kernel's wrapper agree on one instruction set.

/// Mesa/panthor subqueue order of the three streams in an PLJ110 render group.
pub const SUBQUEUE_VERTEX_TILER: u32 = 0;
pub const SUBQUEUE_FRAGMENT: u32 = 1;
pub const SUBQUEUE_COMPUTE: u32 = 2;

pub const fn nop() -> u64 {
    0
}
pub const fn move48(reg: u64, value: u64) -> u64 {
    (value & 0xffff_ffff_ffff) | (reg << 48) | 0x0100_0000_0000_0000
}
pub const fn move32(reg: u64, value: u64) -> u64 {
    (value & 0xffff_ffff) | (reg << 48) | 0x0200_0000_0000_0000
}
pub const fn wait(mask: u64) -> u64 {
    (mask << 16) | 0x0300_0000_0000_0000
}
pub const fn call(address_reg: u64, length_reg: u64) -> u64 {
    (length_reg << 32) | (address_reg << 40) | 0x2000_0000_0000_0000
}
pub const fn sync_set64(address_reg: u64, data_reg: u64) -> u64 {
    (data_reg << 32) | (address_reg << 40) | 0x3400_0000_0000_0000
}

/// A little-endian word stream.
#[derive(Default)]
pub struct StreamWriter {
    words: Vec<u64>,
}

impl StreamWriter {
    pub fn new() -> Self {
        Self::default()
    }
    pub fn from_words(words: Vec<u64>) -> Self {
        Self { words }
    }
    pub fn push(&mut self, w: u64) {
        self.words.push(w);
    }
    pub fn len_bytes(&self) -> usize {
        self.words.len() * 8
    }
    pub fn is_empty(&self) -> bool {
        self.words.is_empty()
    }
    pub fn words(&self) -> &[u64] {
        &self.words
    }
    /// Transfer the finished command words to the fault history without a copy.
    pub fn into_words(self) -> Vec<u64> {
        self.words
    }
    pub fn write_le(&self, out: &mut [u8]) -> usize {
        let n = self.len_bytes().min(out.len() / 8 * 8);
        #[cfg(target_endian = "little")]
        // SAFETY: n <= words byte length and n <= out.len(); the ranges do not overlap
        // (out is the ring/window mapping, words are heap-owned).
        unsafe {
            core::ptr::copy_nonoverlapping(self.words.as_ptr().cast::<u8>(), out.as_mut_ptr(), n);
        }
        #[cfg(not(target_endian = "little"))]
        for (i, w) in self.words.iter().take(n / 8).enumerate() {
            out[i * 8..i * 8 + 8].copy_from_slice(&w.to_le_bytes());
        }
        n
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn finished_stream_keeps_storage_and_order() {
        let mut writer = StreamWriter::new();
        for i in 0..980 { writer.push(i); }
        let storage = writer.words().as_ptr();
        let history = writer.into_words();
        assert_eq!(storage, history.as_ptr());
        assert!(history.into_iter().eq(0..980));
    }

    // Literal transcriptions of plj110_render_cs.inc (kernel), kept textual so a kernel change shows up here.
    fn k_move48(reg: u64, value: u64) -> u64 { value | (reg << 48) | 0x100000000000000 }
    fn k_move32(reg: u64, value: u64) -> u64 { value | (reg << 48) | 0x200000000000000 }
    fn k_call(address: u64, length: u64) -> u64 { (length << 32) | (address << 40) | 0x2000000000000000 }
    fn k_wait(mask: u64) -> u64 { (mask << 16) | 0x300000000000000 }
    fn k_sync_set64(address: u64, data: u64) -> u64 { (data << 32) | (address << 40) | 0x3400000000000000 }
    fn k_sync_wait64_gt(address: u64, data: u64) -> u64 { (1u64 << 28) | (data << 32) | (address << 40) | 0x3500000000000000 }

    #[test]
    fn matches_kernel_encodings() {
        for reg in [0u64, 4, 90, 94] {
            assert_eq!(move48(reg, 0x1234_5678_9abc), k_move48(reg, 0x1234_5678_9abc));
            assert_eq!(move32(reg, 0xdead_beef), k_move32(reg, 0xdead_beef));
            assert_eq!(call(reg, reg + 2), k_call(reg, reg + 2));
            assert_eq!(sync_set64(reg, reg + 2), k_sync_set64(reg, reg + 2));
            let packed = crate::mali_v14::CSSYNCWAIT64 {
                error_reject: false,
                condition: crate::mali_v14::enums::cs_condition::GREATER,
                data: (reg + 2) as u32,
                address: reg as u32,
                ..Default::default()
            }
            .pack()
            .unwrap();
            let expected = (packed[0] as u64) | ((packed[1] as u64) << 32);
            assert_eq!(k_sync_wait64_gt(reg, reg + 2), expected);
        }
        assert_eq!(wait(0xffff), k_wait(0xffff));
        assert_eq!(nop(), 0);
    }

    #[test]
    fn writer_le() {
        let mut w = StreamWriter::new();
        w.push(0x0102_0304_0506_0708);
        let mut out = [0u8; 8];
        assert_eq!(w.write_le(&mut out), 8);
        assert_eq!(out, [8, 7, 6, 5, 4, 3, 2, 1]);
    }
}
