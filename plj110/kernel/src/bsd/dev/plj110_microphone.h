/* PLJ110 microphone ABI v1: fixed-width fields, no user pointers. */
#ifndef PLJ110_MICROPHONE_H
#define PLJ110_MICROPHONE_H
#include <stdint.h>
#include <sys/ioccom.h>
#define PLJ110_MIC_DEVICE "/dev/plj110-mic"
#define PLJ110_MIC_STATUS_DEVICE "/dev/plj110-mic-status"
#define PLJ110_MIC_RATE 48000u
#define PLJ110_MIC_FRAME_BYTES 2u
#define PLJ110_MIC_SOURCE_INTERNAL 1u
#define PLJ110_MIC_READY 1u
#define PLJ110_MIC_RUNNING 2u
#define PLJ110_MIC_FAULT 4u
#define PLJ110_MIC_RING_FRAMES 32768u
/* Nonblocking read contract 1: for requests up to max_read_frames, either
 * dequeue the entire request or return EAGAIN without consuming any PCM.
 * User-copy failure can still consume/drop frames and must fault the client.
 * Larger requests return at most max_read_frames. Blocking reads unchanged.
 * This capability is not hardware READY or a measured capture clock. */
#define PLJ110_MIC_READ_EXACT_NONBLOCK 1u
#define PLJ110_MIC_MAX_READ_FRAMES 4096u
struct plj110_mic_status {
    uint32_t version, mode, flags, supported_sources;
    uint32_t rate, channels, sample_bits, last_errno;
    uint64_t generation, captured_frames, read_frames, dropped_frames;
    uint64_t last_host_time;
    /* Former reserved words; v1/104B/ioctl numbers remain unchanged.
     * Old kernels report zero: clients must qualify before one-shot START. */
    uint32_t queued_frames, source, read_contract, max_read_frames, reserved[4];
};
#ifdef __cplusplus
static_assert(sizeof(struct plj110_mic_status)==104,"PCM status ABI size");
#else
_Static_assert(sizeof(struct plj110_mic_status)==104,"PCM status ABI size");
#endif
struct plj110_mic_config {
    uint32_t version, rate, channels, sample_bits, source, reserved[3];
};
#define PLJ110_MIC_GET_STATUS _IOR('M', 0x90, struct plj110_mic_status)
#define PLJ110_MIC_START _IOW('M', 0x91, struct plj110_mic_config)
#define PLJ110_MIC_STOP _IO('M', 0x92)
/* Independent diagnostics v1; old PCM/status ABI stays unchanged. Reading
 * this never powers the codec or starts calibration/recording. */
#define PLJ110_MIC_HW_POWERED 1u
#define PLJ110_MIC_HW_CALIBRATED 2u
#define PLJ110_MIC_HW_CAPTURE 4u
#define PLJ110_MIC_HW_RESTORE_FAILED 8u
enum plj110_mic_hardware_stage {
    PLJ110_MIC_HW_UNBOUND, PLJ110_MIC_HW_RESOURCES, PLJ110_MIC_HW_ID,
    PLJ110_MIC_HW_INIT, PLJ110_MIC_HW_CALIBRATION, PLJ110_MIC_HW_ADC,
    PLJ110_MIC_HW_DMA, PLJ110_MIC_HW_STOPPED
};
/* First failed codec unwind operation, not proof of DMA/bus quiescence.
 * NONE also covers older kernels which left these reserved words zero. */
enum plj110_mic_hardware_restore_stage {
    PLJ110_MIC_HW_RESTORE_NONE, PLJ110_MIC_HW_RESTORE_TEST,
    PLJ110_MIC_HW_RESTORE_LOOPBACK, PLJ110_MIC_HW_RESTORE_TX,
    PLJ110_MIC_HW_RESTORE_AFE_PADS, PLJ110_MIC_HW_RESTORE_CODEC_PADS,
    PLJ110_MIC_HW_RESTORE_CLOCKS, PLJ110_MIC_HW_RESTORE_VAUD18,
    PLJ110_MIC_HW_RESTORE_KEYS, PLJ110_MIC_HW_RESTORE_ANALOG,
    PLJ110_MIC_HW_RESTORE_DIGITAL
};
struct plj110_mic_hardware_status {
    uint32_t version, stage, flags, last_errno, restore_errno;
    uint32_t swcid, internal_ready, scanned_phases;
    int32_t chosen_phase[2], cycle[2];
    uint32_t monitor, last_register;
    uint64_t calibration_ns;
    /* Former reserved words; size, version and ioctl number stay unchanged.
     * restore_register uses bit31 for AFE offsets, otherwise codec address. */
    uint32_t vaud18_monitor, restore_register, restore_stage, reserved;
};
#ifdef __cplusplus
static_assert(sizeof(struct plj110_mic_hardware_status)==80,"hardware ABI size");
#else
_Static_assert(sizeof(struct plj110_mic_hardware_status)==80,"hardware ABI size");
#endif
#define PLJ110_MIC_GET_HARDWARE _IOR('M', 0x93, struct plj110_mic_hardware_status)
/* Explicit root-only cold power diagnostic. Never starts ADC, calibration
 * loopback or DMA; no READY/source publication. One attempt per boot.
 * GET_BOARD is a snapshot only, including after a failed ioctl. */
#define PLJ110_MIC_POWER_PROBE _IO('M', 0x94)
#define PLJ110_MIC_BOARD_ATTEMPTED 1u
#define PLJ110_MIC_BOARD_POWER_OK 2u
#define PLJ110_MIC_BOARD_RESTORED 4u
#define PLJ110_MIC_BOARD_RETAINED 8u
enum plj110_mic_board_stage {
    PLJ110_MIC_BOARD_UNTRIED, PLJ110_MIC_BOARD_BASELINE, PLJ110_MIC_BOARD_WAKE,
    PLJ110_MIC_BOARD_BUS, PLJ110_MIC_BOARD_XO, PLJ110_MIC_BOARD_CODEC,
    PLJ110_MIC_BOARD_RESTORE, PLJ110_MIC_BOARD_OFF
};
struct plj110_mic_board_status {
    uint32_t version, stage, flags, last_errno, restore_errno;
    uint32_t gpio9_before, gpio9_after, sleep_before, sleep_after;
    uint32_t sleep_stat, sleep_stat2, gate_before, gate_after;
    uint32_t bus_status, bus_start, bus_fifo, last_register;
    uint32_t xo_before, xo_after, timing_hz;
    /* Former reserved words, ABI/number unchanged. First terminal SCP-I2C1
     * controller fault offset/errno, not codec address or ownership proof.
     * Both zero on old kernels/untried paths; zero is not success evidence. */
    uint32_t bus_fault_register, bus_fault_errno, reserved[2];
};
#ifdef __cplusplus
static_assert(sizeof(struct plj110_mic_board_status)==96,"board ABI size");
#else
_Static_assert(sizeof(struct plj110_mic_board_status)==96,"board ABI size");
#endif
#define PLJ110_MIC_GET_BOARD _IOR('M', 0x95, struct plj110_mic_board_status)
/* Shares POWER_PROBE's one-attempt budget. Real cold power + MTKAIF loopback
 * phase scan only: never enables ADC/DMA or publishes a PCM source. */
#define PLJ110_MIC_CALIBRATE _IO('M', 0x96)
#define PLJ110_MIC_AFE_ATTEMPTED 1u
#define PLJ110_MIC_AFE_ACQUIRED 2u
#define PLJ110_MIC_AFE_CALIBRATED 4u
#define PLJ110_MIC_AFE_RESTORED 8u
#define PLJ110_MIC_AFE_RETAINED 16u
/* INIT/SIDEBANDS have no inverse in the vendor API; these mean ISSUED,
 * including errors, not that secure configuration was rolled back. */
#define PLJ110_MIC_AFE_INIT_ISSUED 32u
#define PLJ110_MIC_AFE_SIDEBANDS_ISSUED 64u
#define PLJ110_MIC_AFE_SRAM_HELD 128u
/* GET_AFE.last_register: untagged = AFE offset; bit30 = SPM_BASE offset.
 * This labels a failed AO power/protection access prerequisite, not a DMA
 * completion/ownership observation. ABI v1/192B/ioctl0plj1107 is unchanged.
 */
#define PLJ110_MIC_AFE_REGISTER_SPM (1u<<30)
enum plj110_mic_afe_stage {
    PLJ110_MIC_AFE_UNTRIED, PLJ110_MIC_AFE_BASELINE, PLJ110_MIC_AFE_SMC_INIT,
    PLJ110_MIC_AFE_DOMAINS, PLJ110_MIC_AFE_MUX, PLJ110_MIC_AFE_GATES,
    PLJ110_MIC_AFE_SMC_SRAM, PLJ110_MIC_AFE_ENGINE, PLJ110_MIC_AFE_PADS,
    PLJ110_MIC_AFE_SCAN, PLJ110_MIC_AFE_RESTORE, PLJ110_MIC_AFE_OFF
};
struct plj110_mic_afe_status {
    uint32_t version, stage, flags, last_errno, restore_errno;
    uint32_t ap_vote_before, ap_vote_after, all_vote_before, all_vote_after;
    uint32_t ack_before, ack_after, done;
    uint32_t vlp_before, vlp_after, fenc_before, fenc_after;
    uint32_t top0_before, top0_after, top4_before, top4_after;
    uint32_t engine_before, engine_after, engine_monitor;
    uint32_t spm_before, spm_after, cbip_before, cbip_after, last_register;
    /* Pins 98,100,101,102,103: mode[4:0], DIR8, IES9, SMT10, PU11, PD12.
     * 99/drive strength are never changed. IES is observed, not enabled by
     * the vendor input-schmitt-enable state. */
    uint32_t pins_before[5], pins_after[5];
    uint32_t foreign_vote_before, foreign_vote_after; /* XPU1..9 AUDIO bit, by XPU */
    int64_t smc_result[4]; /* INIT(0), SIDEBANDS(7), SRAM_REQ(3), REL(4) */
};
#define PLJ110_MIC_GET_AFE _IOR('M', 0x97, struct plj110_mic_afe_status)
/* Named AIN0/PGA_L/ADC_L only: board microphone position is unproven.
 * Ordinary DCC/2.7V bias0+2, bounded RC readback then power-off restore.
 * Shares the cold diagnostic budget; no UL SRC/TX/DMA or READY publication. */
#define PLJ110_MIC_ANALOG_L _IO('M', 0x98)
#define PLJ110_MIC_ANALOG_ATTEMPTED 1u
#define PLJ110_MIC_ANALOG_PREPARED 2u
#define PLJ110_MIC_ANALOG_RC_OK 4u
#define PLJ110_MIC_ANALOG_RESTORED 8u
#define PLJ110_MIC_ANALOG_RETAINED 16u
/* Completed final masked RW qualification, not sound or DMA readiness. */
#define PLJ110_MIC_ANALOG_READBACK 32u
enum plj110_mic_analog_stage {
    PLJ110_MIC_ANALOG_UNTRIED, PLJ110_MIC_ANALOG_ID, PLJ110_MIC_ANALOG_BASELINE,
    PLJ110_MIC_ANALOG_INIT, PLJ110_MIC_ANALOG_CLOCKS, PLJ110_MIC_ANALOG_BIAS,
    PLJ110_MIC_ANALOG_DCC, PLJ110_MIC_ANALOG_PGA, PLJ110_MIC_ANALOG_ADC,
    PLJ110_MIC_ANALOG_RC, PLJ110_MIC_ANALOG_RESTORE, PLJ110_MIC_ANALOG_OFF
};
struct plj110_mic_analog_status {
    uint32_t version, stage, flags, last_errno, restore_errno;
    uint32_t hwcid_h, hwcid_l, ain, adc, mic_type, bias_mv, gain_x2, rc_sw, rc_monitor;
    uint32_t pga_active, adc_active, bias0_active, bias2_active, dcc_active;
    uint32_t clksq_active, clocks_active;
    uint32_t pga_after, adc_after, bias0_after, bias2_after, dcc_after;
    uint32_t journal_count, journal_restored, last_register, reserved;
    uint64_t elapsed_ns;
};
#define PLJ110_MIC_GET_ANALOG _IOR('M', 0x99, struct plj110_mic_analog_status)
/* Explicit cold ADC_L -> codec UL1 -> R-MISO1 -> AFE UL0 diagnostic.
 * GET is memory-only. Shares the one-attempt budget; never starts a memif,
 * delivers PCM or publishes READY. READBACK is configuration, not sound proof.
 * Codec IIR is deliberately bypassed; AFE IIR has explicit 35Hz coefficients. */
#define PLJ110_MIC_DIGITAL_L _IO('M', 0x9a)
#define PLJ110_MIC_DIGITAL_ATTEMPTED 1u
#define PLJ110_MIC_DIGITAL_CODEC_ON 2u
#define PLJ110_MIC_DIGITAL_AFE_ON 4u
#define PLJ110_MIC_DIGITAL_READBACK 8u
#define PLJ110_MIC_DIGITAL_RESTORED 16u
#define PLJ110_MIC_DIGITAL_RETAINED 32u
#define PLJ110_MIC_DIGITAL_CODEC_RESTORE_CHECKED 64u
#define PLJ110_MIC_DIGITAL_AFE_RESTORE_CHECKED 128u
enum plj110_mic_digital_stage {
    PLJ110_MIC_DIGITAL_UNTRIED, PLJ110_MIC_DIGITAL_PREREQUISITES,
    PLJ110_MIC_DIGITAL_BASELINE, PLJ110_MIC_DIGITAL_CODEC_CLOCKS,
    PLJ110_MIC_DIGITAL_CODEC_SRC, PLJ110_MIC_DIGITAL_CODEC_TX,
    PLJ110_MIC_DIGITAL_AFE_CONFIG, PLJ110_MIC_DIGITAL_AFE_ENABLE,
    PLJ110_MIC_DIGITAL_OBSERVE, PLJ110_MIC_DIGITAL_RESTORE, PLJ110_MIC_DIGITAL_OFF
};
struct plj110_mic_digital_status {
    uint32_t version, stage, flags, last_errno, restore_errno;
    uint32_t nominal_rate, delay_data, delay_cycle;
    /* SRC = CON0_2:CON0_1:CON0_0; TOP = AUDIO_TOP_CON0:AFE_TOP_CON0. */
    uint32_t codec_src, codec_top, codec_tx[2], codec_pad, codec_mux[2], codec_mode4;
    uint32_t codec_after_src, codec_after_top, codec_after_tx[2], codec_after_pad, codec_after_mode4;
    uint32_t afe_ul, afe_rx[2], afe_pad, afe_clock, afe_gate, afe_monitor[2];
    uint32_t afe_after_ul, afe_after_rx[2], afe_after_pad, afe_after_clock, afe_after_gate;
    uint32_t codec_journal_count, codec_journal_restored, afe_journal_count, afe_journal_restored;
    /* bit31 distinguishes AFE offsets from codec addresses; no MMIO on GET. */
    uint32_t last_register;
    /* First digital codec rollback failure, independent of the input error.
     * Zero on older kernels/unattempted paths, not proof of restoration. */
    uint32_t codec_restore_register, codec_restore_errno;
    /* First AFE digital rollback failure, bit31-tagged register offset.
     * These consume reserved words; v1 remains 192 bytes / ioctl 0x9b. */
    uint32_t afe_restore_register, afe_restore_errno, reserved[1];
    uint64_t elapsed_ns;
};
#define PLJ110_MIC_GET_DIGITAL _IOR('M', 0x9b, struct plj110_mic_digital_status)
/* Cached VUL1 qualification/stream evidence, independent of existing ABIs.
 * digital-l only reads registers while its AFE lease is held. SRAM_REQUEST
 * is a power request, NOT an allocator or a DMA drain acknowledgement.
 * ELIGIBLE/IDLE/ROUTE_EMPTY must never be interpreted as PCM or READY. */
#define PLJ110_MIC_DMA_ATTEMPTED 1u
#define PLJ110_MIC_DMA_REGISTERS_VALID 2u
#define PLJ110_MIC_DMA_IDLE 4u
#define PLJ110_MIC_DMA_ROUTE_EMPTY 8u
#define PLJ110_MIC_DMA_BOUND 16u
#define PLJ110_MIC_DMA_STARTED 32u
#define PLJ110_MIC_DMA_DRAINED 64u
#define PLJ110_MIC_DMA_RESTORED 128u
#define PLJ110_MIC_DMA_RETAINED 256u
#define PLJ110_MIC_DMA_NEED_MAP 1u
#define PLJ110_MIC_DMA_NEED_OWNER 2u
#define PLJ110_MIC_DMA_NEED_COPY 4u
#define PLJ110_MIC_DMA_NEED_QUIESCE 8u
#define PLJ110_MIC_DMA_NEED_SOURCE_ID 16u
enum plj110_mic_dma_stage { PLJ110_MIC_DMA_UNBOUND, PLJ110_MIC_DMA_BASELINE,
    PLJ110_MIC_DMA_CONFIG, PLJ110_MIC_DMA_ENABLE, PLJ110_MIC_DMA_POLL,
    PLJ110_MIC_DMA_DISABLE, PLJ110_MIC_DMA_DRAIN, PLJ110_MIC_DMA_RESTORE,
    PLJ110_MIC_DMA_OFF };
struct plj110_mic_dma_status {
    uint32_t version, stage, flags, last_errno, restore_errno;
    uint32_t blockers, eligible, adc_channel, ring_bytes, memif_con0;
    uint32_t active_memifs, last_register;
    uint32_t con0_before, con0_after, monitor_before, monitor_after;
    uint32_t route[2][7]; /* words 0,1,2,4,5,6,7; never read reserved word3 */
    uint32_t journal_count, journal_restored, pending_flags, restore_register;
    uint64_t base, end, cur_before, cur_after, observed_frames, dropped_frames, elapsed_ns;
};
#define PLJ110_MIC_GET_DMA _IOR('M', 0x9c, struct plj110_mic_dma_status)
/* Read-only UL0 COMB_OUT shadow witness captured inside digital-l/prepare.
 * Reads are NOT hardware frames: no data-ready, atomic pair or sample-clock
 * evidence. Signed24 is a two's-complement interpretation of bits23:0, not
 * negotiated PCM. Changes/zero/constant data do not prove acoustic identity.
 * GET never accesses hardware or spends another cold transaction. */
#define PLJ110_MIC_SIGNAL_ATTEMPTED 1u
#define PLJ110_MIC_SIGNAL_COMPLETE 2u
#define PLJ110_MIC_SIGNAL_CH1_CHANGED 4u
#define PLJ110_MIC_SIGNAL_CH2_CHANGED 8u
#define PLJ110_MIC_SIGNAL_RESTORED 16u
#define PLJ110_MIC_SIGNAL_RETAINED 32u
struct plj110_mic_signal_channel {
    uint32_t raw_first, raw_last; /* complete MON word, including controls */
    int32_t first, last, minimum, maximum;
    uint32_t changes, zero_reads;
    int64_t sum;
    uint64_t sum_squares;
};
struct plj110_mic_signal_status {
    uint32_t version, flags, last_errno, restore_errno;
    uint32_t target_reads, reads, interval_us, last_register;
    uint64_t elapsed_ns;
    uint32_t ul_control, sync_first[2], sync_last[2], rejected_read;
    struct plj110_mic_signal_channel channel[2];
    uint32_t reserved[8];
};
#define PLJ110_MIC_GET_SIGNAL _IOR('M', 0x9d, struct plj110_mic_signal_status)
/* Same status ABI, non-waiting PCM-lock snapshot for real-time HAL callers.
 * EAGAIN means contention, not hardware failure. No MMIO, consumption,
 * readiness assertion or fallback to an older cached stream generation. */
#define PLJ110_MIC_GET_STATUS_NOWAIT _IOR('M', 0x9e, struct plj110_mic_status)
#ifdef KERNEL
#include <stdbool.h>
/* Internal DMA address-space/memory contract, not a userspace PCM format. */
#define PLJ110_MIC_DMA_MEMORY_SRAM 1u
#define PLJ110_MIC_DMA_MEMORY_DRAM 2u
/* Thread context only. start/commit/stop are serialized WITHOUT the PCM
 * lock. stop must disable/drain DMA and restore owned rails/clocks even after
 * a partially failed start/commit. start may arm DMA but MUST NOT deliver or
 * consume ring data. commit is called only after RUNNING/generation publication
 * and authorizes the worker. Failure latches FAULT; no automatic retry. */
#define PLJ110_MIC_BACKEND_COLD_ONESHOT 1u
struct plj110_mic_backend {
    uint32_t version, flags; /* private v3, optional COLD_ONESHOT */
    int (*start)(uint64_t generation);
    int (*commit)(uint64_t generation);
    int (*stop)(void);
};
int plj110_mic_register_backend(const struct plj110_mic_backend *);
/* Only real, cache-synchronized PCM. No IRQ-context calls or test patterns.
 * last_host_time is the monotonic host time of the last sample in this block.
 * ENOBUFS rejects the entire block without overwriting queued PCM; backend
 * must stop/fault on a delivery error, not silently skip/rebase and resume. */
int plj110_mic_deliver(uint64_t generation, const int16_t *, uint32_t frames,
                   uint64_t last_host_time);
void plj110_mic_backend_fault(uint64_t generation, int error);
void plj110_mic_backend_drop(uint64_t generation, uint32_t frames);
void plj110_microphone_init(void);
/* Boot-time capture check (plj110_mic_boot): the same START/commit/STOP path as
 * the ioctl, PCM drained in-kernel for statistics only. Nothing is stored,
 * written to disk or played back. Holds the device open for its duration. */
struct plj110_mic_capture_result {
    int start_errno, run_errno, stop_errno, last_errno;
    uint64_t frames, captured, dropped, zeros;
    int64_t sum;
    uint64_t sum_squares;
    int32_t min, max;
    int16_t first[8];
};
int plj110_mic_kernel_capture(uint32_t ms, struct plj110_mic_capture_result *);
#endif
#endif
