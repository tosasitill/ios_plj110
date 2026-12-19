/* Kernel-private ISP8s CAMSV0 configuration/receive/TG journal; never a DMA lease. */
#ifndef PLJ110_CAMERA_SV_HW_H
#define PLJ110_CAMERA_SV_HW_H
#ifdef KERNEL
#include <stdint.h>
#define PLJ110_CAM_SV_HW_ATTEMPTED 1u
#define PLJ110_CAM_SV_HW_SNAPSHOT 2u
#define PLJ110_CAM_SV_HW_CONFIGURED 4u
#define PLJ110_CAM_SV_HW_RESTORED 8u
#define PLJ110_CAM_SV_HW_RETAINED 16u
#define PLJ110_CAM_SV_HW_REQUEST 32u
#define PLJ110_CAM_SV_HW_FBC_EMPTY 64u
#define PLJ110_CAM_SV_HW_FBC_CREDIT 128u
#define PLJ110_CAM_SV_HW_RECEIVE_ARMED 256u
#define PLJ110_CAM_SV_HW_RECEIVE_QUIESCENT 512u
#define PLJ110_CAM_SV_HW_GATE_ARMED 1024u
#define PLJ110_CAM_SV_HW_GATE_STOPPED 2048u
#define PLJ110_CAM_SV_HW_CREDIT_SPENT 4096u /* Natural owned DONE, NOT map retirement. */
#define PLJ110_CAM_SV_HW_GATE_RESTORED 8192u
#define PLJ110_CAM_SV_CREDIT_EMPTY 0u
#define PLJ110_CAM_SV_CREDIT_PENDING 1u
#define PLJ110_CAM_SV_CREDIT_ACCEPTED 2u
#define PLJ110_CAM_SV_RECEIVE_IDLE 0u
#define PLJ110_CAM_SV_RECEIVE_PENDING 1u
#define PLJ110_CAM_SV_RECEIVE_ARMED 2u
#define PLJ110_CAM_SV_RECEIVE_QUIESCING 3u
#define PLJ110_CAM_SV_RECEIVE_QUIESCENT 4u
#define PLJ110_CAM_SV_RECEIVE_FIELDS 4u
#define PLJ110_CAM_SV_GATE_IDLE 0u
#define PLJ110_CAM_SV_GATE_PENDING 1u
#define PLJ110_CAM_SV_GATE_ARMED 2u
#define PLJ110_CAM_SV_GATE_STOPPING 3u
#define PLJ110_CAM_SV_GATE_STOPPED 4u
#define PLJ110_CAM_SV_GATE_RESTORING 5u
#define PLJ110_CAM_SV_GATE_RESTORED 6u
#define PLJ110_CAM_SV_GATE_FIELDS 3u
#define PLJ110_CAM_SV_GATE_STEPS 8u
#define PLJ110_CAM_SV_HW_GEOMETRY_FIELDS 10u
#define PLJ110_CAM_SV_HW_CONFIG_FIELDS 44u
/* Geometry fields0..9, Android DMA/CQI thresholds10..43, then
 * A0 base low/high, tag0 FH_SPARE and FBC0.
 * This result is kernel-private, not the userspace frame/ioctl ABI. */
#define PLJ110_CAM_SV_HW_FIELDS 48u
struct plj110_camera_sv_hw_status {
    uint64_t sensor_epoch, command, completed, dirty;
    uint32_t sensor, flags, last_errno, restore_errno;
    uint32_t pending, commit_pending, db_phase, db_issued, terminal;
    uint32_t sampled, db_before[2], db_after[2];
    uint32_t before[PLJ110_CAM_SV_HW_FIELDS], target[PLJ110_CAM_SV_HW_FIELDS];
    uint32_t after[2][PLJ110_CAM_SV_HW_FIELDS];
    uint64_t request_generation, request_capture_id;
    uint32_t request_sequence, request_errno;
    uint32_t fbc_sampled, fbc_before[2], fbc_after[2], fbc_errno;
    uint32_t credit_phase, credit_issued, credit_seen, credit_ack, credit_samples, credit_errno;
    uint32_t credit_control[2], credit_target[2];
    uint32_t receive_phase, receive_issued, receive_off_issued;
    uint32_t receive_seen[2], receive_off_seen[2], receive_samples, receive_errno;
    uint32_t receive_before[PLJ110_CAM_SV_RECEIVE_FIELDS], receive_target[PLJ110_CAM_SV_RECEIVE_FIELDS];
    uint32_t receive_after[2][PLJ110_CAM_SV_RECEIVE_FIELDS];
    uint32_t gate_phase, gate_pending, gate_issued, gate_seen[2], gate_samples, gate_errno;
    uint32_t gate_before[PLJ110_CAM_SV_GATE_FIELDS], gate_after[2][PLJ110_CAM_SV_GATE_FIELDS];
    uint32_t gate_prior[PLJ110_CAM_SV_GATE_STEPS], gate_target[PLJ110_CAM_SV_GATE_STEPS];
    uint32_t credit_retire_attempted, credit_retired, credit_retire_samples;
    uint32_t credit_spent_count[2], credit_restore_issued, credit_restore_seen;
    uint32_t gate_restore_attempted, gate_restore_issued, gate_restore_seen, gate_restore_samples;
};
/* configure_outmux invokes the real locked engine after OUTMUX consumption.
 * It writes tag0 packed RAW10 geometry, A0 stride/burst, group0 and
 * first/last tag, and the normal CAMSV0 DMA/CQI FIFO threshold configuration
 * from mtk_cam_sv_dmao_common_config/get_sv_dma_th_setting (MT6993 defaults,
 * static FIFO mode), then follows the upstream DB_EN down/up sequence. Only
 * sampled complete outer/inner targets prove configuration consumption;
 * no inner data writes, force-load, FBC, address, IRQ, CQ or DMA enable.
 * CQI threshold configuration never starts a CQ fetch or changes its base.
 * The same config lifetime separately journals ISP8s default DDR/COH/BW
 * software SET/OR_CQ requests. Command/SW_R observations are kept outside
 * ordinary restore fields; only normal final reset plus actual cold request
 * readback can release them, after natural frame/translation retirement.
 * The separate normal IRQ begin path, AFTER an actual S1 lease/RAW arm,
 * journals A0 base low/high and the frame's tag0 FH_SPARE, then initializes
 * tag0 FBC_EN without RCNT, reset, lock, subsampling or valid/sub ratio.
 * Before the single RCNT command, empty FBC1 snapshots remain EXACTLY unchanged;
 * EMPTY means no observed credit mutation, not a hardware/AXI drain grant.
 * Other tags and all source/DMA/CMOS/VF/CQ enables are off at this stage. It checks
 * the same request/lease before every store and consumes the complete
 * outer/inner target BEFORE GIC publication. REQUEST means inactive
 * address/metadata consumption, not a DMA/source/credit enable or frame.
 * AFTER all three GIC lines are actually published, begin emits exactly one
 * outer RCNT command for that immutable S1 request. It accepts credit only
 * after two complete both-bank observations of RCNT+1(mod256), CNT=1,
 * unchanged WCNT/DROP/reserved, and original EN control with RCNT cleared.
 * No DB pulse/no-op/retry can replay that command; PENDING timeout is terminal.
 * CREDIT means this observed command acceptance, not frame completion or
 * hardware's single-frame write/drain guarantee. The credit helper itself
 * leaves source/DMA off. Begin next journals four normal RW receive enables:
 * SW_DONE group0, SRAM/tag0 ERR, tag0 SOF and IMG0A DMA, with complete actual
 * both-bank targets twice for each single store, no DB/RCNT/reset/CQ write.
 * Begin next journals normal CMOS_EN, FLUSH_ALL_SRC_DIS and VFDATA_EN.
 * PHY/MAC lanes/OUTMUX DL/sensor source remain off; FBC1 remains at the
 * accepted credit target. RECEIVE/GATE_ARMED are not producer/frame/drain.
 * Close first stops only this input-inactive TG: TG_MODE_OFF, VF off, TG DB
 * bit8 up/down and CMOS off, then receive enables, all before GIC masking.
 * Every step needs two complete actual both-bank targets, including BOTH
 * TG DB phases. Same-value ordinary controls are only observed, not written;
 * issued stores are never repeated or canceled using the original value.
 * STOPPED describes actual gate stop (TG_MODE_OFF/FLUSH retained), not cold
 * restoration, credit revocation, dependency release or RAW/AXI/map drain.
 * Per-bank target observations never regress; raw receiver observations are
 * journaled before historical comparisons, not adopted by canonicalization.
 * QUIESCENT describes four actual disabled controls only, not RAW/AXI/map
 * drain, prior-counter restoration, credit cancellation or dependency release.
 * An issued credit always prohibits rearm. Ordinary config restore additionally
 * requires the private actual OFF/DONE/CPU/worker/GIC/DMA-stop-restored receipt,
 * two fresh OFF/hold0/FF AP samples and immutable natural WCNT+1/CNT0. SPENT
 * retains credit_issued/ACCEPTED history, S1 and the same native lease. It is
 * never a caller-provided consumed boolean or full AXI/SMI/SMMU/EMI retirement.
 * After original FBC EN is consumed in both banks, only OUR TG OFF/FLUSH bits
 * may return to before, CMOS/VF remain0, and ordinary FH/address/geometry plus
 * original DB policy may restore. RESTORING/RESTORED track sole SEN store and
 * both-bank monotonic target samples, not a TG DB/reset/credit-return operation.
 * Sensor close retires this journal BEFORE OUTMUX/PHY/MAC/SMI/MM. Pending
 * writes require their actual targets, not cancellation by a prior value.
 * This state is neither GIC/IRQ history nor producer/DMA/cache/worker drain.
 * After ordinary SV and source-component restoration, a separate final
 * sv_reset journal holds SMI/MM until DMA/STG/CQ ACK and request cold
 * readback. Its reset FBC readings never replace this natural frame history.
 * This private status adds no ioctl, READY or ownership claim. */
#endif
#endif
