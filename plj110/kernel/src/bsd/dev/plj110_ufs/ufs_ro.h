#pragma once
/* This copy is linked only into the native kernel, never into the shim. */
#define PLJ110U_EXTENT_WRITES 1
#include <stddef.h>
#include <stdint.h>

/* Kernel-only bounce aperture. Each PRD is limited to 256 KiB (UFSHCI);
 * eight PRDs permit 2 MiB in one polled command.
 * The shim retains its separate, qualified 64 KiB allocation/layout. */
#define PLJ110U_DATA_OFFSET 0x4000U
#define PLJ110U_DATA_SIZE 0x200000U
#define PLJ110U_DMA_SIZE (PLJ110U_DATA_OFFSET + PLJ110U_DATA_SIZE)
#define PLJ110U_PRD_SIZE 0x40000U
#define PLJ110U_PRD_COUNT (PLJ110U_DATA_SIZE / PLJ110U_PRD_SIZE)
/* Default to the full 2 MiB bounce window (8 PRDs): single-slot polling
 * under the global transport mutex makes command count the large-IO cost.
 * plj110_ufs_xfer_kb=1024 restores the previous 1 MiB cap. */
#define PLJ110U_DEFAULT_DATA_SIZE PLJ110U_DATA_SIZE
#define PLJ110U_COMMAND_TIMEOUT_US 1000000U
/* Read-only direct DMA (P1): PRDT entries may point at the caller's buffer pages
 * instead of the bounce window, removing the bounce->buf memcpy. The PRDT lives
 * at dma+0x1400 and the data window starts at 0x4000, so up to 704 entries fit
 * the existing aperture; 160 covers a scattered 2 MiB buffer at 16 KiB pages
 * (129 worst case) with margin. More segments than that fall back to bounce.
 * Writes always stay on bounce. XNU keeps legacy direct DMA disabled until timeout quiescence is proven. */
#define PLJ110U_PRDT_OFFSET 0x1400U
#define PLJ110U_PRD_MAX 160U
/* command() returns this (positive, no command submitted) when a requested
 * direct read is ineligible; the caller retries through bounce. */
#define PLJ110U_DIRECT_FALLBACK 1

enum plj110u_error {
 PLJ110U_OK=0, PLJ110U_ARGUMENT=-1, PLJ110U_NOT_READY=-2, PLJ110U_BUSY=-3,
 PLJ110U_DMA_UNVERIFIED=-4, PLJ110U_UNSUPPORTED=-5, PLJ110U_TIMEOUT=-6,
 PLJ110U_RESPONSE=-7, PLJ110U_GEOMETRY=-8, PLJ110U_CRC=-9, PLJ110U_NOT_FOUND=-10,
 PLJ110U_DMA_PENDING=-11, PLJ110U_BOUNDS=-12
};
/* DMA sync must include required barriers/cache maintenance. No storage-write
 * or arbitrary CDB interface is exported. All polling is bounded. */
struct plj110u_segment { uint64_t pa; uint32_t bytes; };
struct plj110u_io {
 void *context;
 uint32_t (*read32)(void *,unsigned);
 void (*write32)(void *,unsigned,uint32_t);
 void (*sync)(void *,unsigned,size_t,int); /* int=0 CPU->DMA, 1 DMA->CPU */
 uint64_t (*now_us)(void *);
 void (*delay_us)(void *,unsigned);
 /* Optional direct-read support (kernel adapter only; NULL = bounce only).
  * direct_segments translates a caller buffer to physical segments (each
  * <=PLJ110U_PRD_SIZE, 64-byte aligned, summing to bytes) or returns nonzero
  * to fall back to bounce. direct_sync does cache maintenance by physical
  * address: cpu=0 before DMA (drop dirty/stale lines so a writeback cannot
  * clobber device data), cpu=1 after DMA (drop lines refilled meanwhile). */
 int (*direct_segments)(void *,const void *,uint32_t,struct plj110u_segment *,unsigned,unsigned *);
 void (*direct_sync)(void *,uint64_t,size_t,int);
 /* Optional native platform guard, called before and after every command.
  * A failure poisons that view; the adapter must poison all shared views too. */
 int (*platform_check)(void *);
 /* Optional MCQ transport (kernel adapter, set only after MCQ is enabled).
  * Submits the 32-byte UTRD built at dma+0 (UCD at dma+0x1000) on the
  * reserved serialized tag, waits for its completion queue entry and
  * stores the CQE OCS into UTRD dword 2. Returns 0 or PLJ110U_TIMEOUT /
  * PLJ110U_DMA_PENDING / PLJ110U_NOT_READY. NULL = legacy doorbell 0. */
 int (*mcq_submit)(void *,uint8_t *,uint32_t);
};
struct plj110u_snapshot {
 uint32_t cap,version,is,ie,hcs,hce,list_lo,list_hi,doorbell,run;
 uint32_t task_doorbell,auto_h8,memcfg;
};
struct plj110u_partition;
struct plj110u_extent;
struct plj110u_host {
 struct plj110u_io io;
 uint8_t *dma;
 uint64_t dma_pa;
 struct plj110u_snapshot saved;
 uint64_t blocks[3];
 uint32_t block_size[3],data_limit;
 uint32_t last_ocs,last_is;
 uint64_t io_commands,io_read_bytes,io_write_bytes,io_device_us,io_total_us,io_max_device_us;
 uint64_t io_poll_count,io_write_range_steps;
 uint64_t io_direct_commands,io_direct_bytes,io_bounce_read_commands,io_direct_fallbacks;
 unsigned direct_enabled;
 struct plj110u_segment direct_segs[PLJ110U_PRD_MAX];
 uint8_t last_response[64],tur_response[64],tag;
 unsigned attached,poisoned;
#if defined(PLJ110U_EXTENT_WRITES)
 const struct plj110u_extent *write_map;
 size_t write_count,write_hint;
 uint64_t write_first,write_partition_blocks,write_blocks;
 unsigned write_lun,write_enabled;
#endif
 unsigned sense_key,sense_asc,sense_ascq,sense_valid,sense_from_upiu;
 unsigned failure_phase,tur_failure_phase,tur_ocs,ready_attempts,sense_requests;
 int sense_request_error;
 unsigned ready_unit_attentions,ready_last_category,ready_last_asc,ready_last_ascq;
};
struct plj110u_partition { uint64_t first,count; uint8_t guid[16]; };
struct plj110u_extent { uint64_t file,part,count; }; /* 4KiB blocks, partition-relative */

void plj110u_snapshot(const struct plj110u_io *,struct plj110u_snapshot *);
int plj110u_open(struct plj110u_host *,const struct plj110u_io *,void *,uint64_t,int);
int plj110u_close(struct plj110u_host *);
int plj110u_device_init(struct plj110u_host *,unsigned *stage);
/* QUERY READ DESCRIPTOR (device, idn 0): bQueueDepth (offset 0x0e). */
int plj110u_device_queue_depth(struct plj110u_host *,unsigned *depth);
int plj110u_inquiry(struct plj110u_host *,unsigned,void *,size_t);
int plj110u_lun_ready(struct plj110u_host *,unsigned);
int plj110u_capacity(struct plj110u_host *,unsigned);
int plj110u_read(struct plj110u_host *,unsigned,uint64_t,uint32_t,void *);
int plj110u_gpt_find(struct plj110u_host *,unsigned,const char *,struct plj110u_partition *);
uint32_t plj110u_crc32(uint32_t,const void *,size_t);
int plj110u_extent_validate(const struct plj110u_extent *,size_t,uint64_t,uint64_t);
int plj110u_image_read(struct plj110u_host *,unsigned,const struct plj110u_partition *,
                   const struct plj110u_extent *,size_t,uint64_t,uint64_t,void *,size_t);

/* Requires a fully validated, immutable map for this partition/geometry.
 * Selected extent and request bounds are still checked on every read. */
int plj110u_image_read_mapped(struct plj110u_host *,unsigned,const struct plj110u_partition *,
                   const struct plj110u_extent *,size_t,uint64_t,uint64_t,void *,size_t);

#if defined(PLJ110U_EXTENT_WRITES)
/* The kernel binds only its validated private map after GPT/header checks.
 * No arbitrary media-write entry point is exported; shim never defines this. */
/* Same range gate write_blocks applies, for transports that build their own
 * WRITE commands (kernel MCQ fast path). 0 = allowed. Not thread-safe:
 * callers serialize (the hint is advisory and rechecked). */
int plj110u_write_allowed(struct plj110u_host *,unsigned,uint64_t,uint32_t);
int plj110u_bind_extent_writes(struct plj110u_host *,unsigned,const struct plj110u_partition *,
                          const struct plj110u_extent *,size_t,uint64_t);
int plj110u_image_write(struct plj110u_host *,uint64_t,const void *,size_t);
int plj110u_sync_image(struct plj110u_host *);
#endif
