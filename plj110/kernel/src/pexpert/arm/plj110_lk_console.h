/* PLJ110 inherited LK command-mode scanout. Included only by pe_serial.c.
 * All addresses/fields match the owner-verified pan50/51 shim path.
 * Preserve CLK/PHY/DSC/route/mutex configuration. GUI also acknowledges only
 * TE_RDY in DSI_INTSTA before waiting for a fresh panel TE.
 * Macros let host tests run this exact code against MMIO/mapping mocks.
 */
#ifndef PLJ110_LK_CONSOLE_H
#define PLJ110_LK_CONSOLE_H
#define PLJ110_LK_FB 0xfc910000ULL
#define PLJ110_LK_RESERVE 0x3660000ULL
#define PLJ110_LK_BYTES (5120u * 2760u)
#define PLJ110_LK_SLOT (5120u * 2784u)
#ifndef PLJ110_LK_MAP_IO
#define PLJ110_LK_MAP_IO(pa) ((volatile uint32_t *)(uintptr_t)ml_io_map((pa), 0x1000))
#define PLJ110_LK_MAP_FB(pa) ((volatile uint32_t *)(uintptr_t)ml_io_map_wcomb((pa), (PLJ110_LK_BYTES + 0x3fff) & ~0x3fff))
#define PLJ110_LK_READ(p, off) ((p)[(off) / 4])
#define PLJ110_LK_WRITE(p, off, value) ((p)[(off) / 4] = (value))
#define PLJ110_LK_FENCE() __asm__ volatile("dsb sy" ::: "memory")
#define PLJ110_LK_PET() plj110_watchdog_pet()
#endif
static volatile uint32_t *plj110_lk_dsi, *plj110_lk_mutex[4];
static volatile uint32_t *plj110_lk_buffers[4];
static uint64_t plj110_lk_addresses[4];
static unsigned plj110_lk_count, plj110_lk_id, plj110_lk_mask, plj110_lk_active;
static volatile uint32_t *plj110_lk_canonical;
static unsigned plj110_lk_submit_lock;
static unsigned plj110_lk_gui_armed;
/* Every scanned EXDMA engine, kept for the read-only layer dump. */
static volatile uint32_t *plj110_lk_engines[13];
static uint64_t plj110_lk_engine_pa[13];
/* GUI double buffer (gpu-wait): the one accepted engine that fetches the
 * canonical slot, the slot it fetches now and the slot the next GUI start
 * programs. MT6993 EXDMA runs with BYPASS_SHADOW (mediatek_v2
 * mtk_disp_ovl_exdma.c mt6993 data: support_shadow=false,
 * need_bypass_shadow=true), so L0_ADDR takes effect at once: it is written
 * only right before a start, with DSI idle, i.e. between two frame fetches.
 * The shim programs the same register (shim/display.c L0_ADDR). Slot 1 is
 * LK's banner layer (engine 3), so the second GUI buffer is slot 2. */
#define PLJ110_LK_SLOT2 (PLJ110_LK_FB + 2ULL * PLJ110_LK_SLOT)
/* NativeMetal V2 Phase 5: slot 3 is the second native scan-out buffer (slots 2 and 3 are handed
 * to the one client holding the display lease, see PLJ110Framebuffer.cpp plj110_scanout_*).
 * Inside the LK reservation like slot 2 (3 * SLOT + BYTES < RESERVE) and programmed through the
 * same L0_ADDR write under the same single-engine rule; never device-tested. */
#define PLJ110_LK_SLOT3 (PLJ110_LK_FB + 3ULL * PLJ110_LK_SLOT)
static volatile uint32_t *plj110_lk_scan_engine;
static unsigned plj110_lk_scan_engines;
static uint64_t plj110_lk_scan_pa = PLJ110_LK_FB, plj110_lk_next_pa = PLJ110_LK_FB;
/* Zero-copy present: the one client-surface PA the framebuffer validated
 * (contiguous, pitch 5120, BGRA, held) for the next GUI start. Retarget
 * accepts exactly this PA in addition to the LK slots; any slot target
 * clears it. Same single-engine + DSI-idle contract as slot retarget. */
static uint64_t plj110_lk_next_surface_pa;
static int plj110_lk_next_surface_centered;
static int plj110_lk_surface_centered;      /* geometry regs currently programmed */
static volatile uint32_t *plj110_lk_blender1; /* EXDMA3 bound blender, LK chain */
/* HWCOMPOSE two-layer: EXDMA4/BLENDER2 already live fetching LK banner
 * (cleared transparent). Layer1 retargets it to a validated CA surface;
 * any non-hwcompose target restores banner PA/geometry. */
static volatile uint32_t *plj110_lk_hwcompose_engine, *plj110_lk_hw_blender;
static uint64_t plj110_lk_hw_banner_pa, plj110_lk_next_hw_pa, plj110_lk_hw_pa;

static int
plj110_lk_layer(volatile uint32_t *p, uint64_t *address, unsigned *swap)
{
 uint32_t en = PLJ110_LK_READ(p, 0x20), layer = PLJ110_LK_READ(p, 0x40);
 uint32_t size = PLJ110_LK_READ(p, 0x48), fmt = PLJ110_LK_READ(p, 0x50);
 uint32_t high = PLJ110_LK_READ(p, 0xf4c);
 *address = PLJ110_LK_READ(p, 0xf40) | ((uint64_t)(high & 15) << 32);
 *swap = (fmt >> 16) & 1u;
 return (en & 1) && (layer & 1) && !(layer & 0x310u) &&
        !(PLJ110_LK_READ(p, 0x300) & 0x600u) &&
        (PLJ110_LK_READ(p, 0x2f4) & 0xffffu) == 5120 &&
        !(PLJ110_LK_READ(p, 0x2f0) & 15u) &&
        (size & 0x3fffu) == 1256 && ((size >> 16) & 0x3fffu) == 2760 &&
        (fmt & 0x2031fu) == 2 && !(high & ~15u) &&
        !PLJ110_LK_READ(p, 0x44) && !PLJ110_LK_READ(p, 0x4c) &&
        *address >= PLJ110_LK_FB && *address <= PLJ110_LK_FB + PLJ110_LK_RESERVE - PLJ110_LK_BYTES &&
        (*address - PLJ110_LK_FB) % PLJ110_LK_SLOT == 0;
}

static int
plj110_lk_prepare(volatile uint32_t *canonical)
{
 static const uint64_t engine[] = {
  0x32930000, 0x32950000, 0x32960000, 0x32970000,
  0x32980000, 0x32990000, 0x329a0000,
  0x32c50000, 0x32c60000, 0x32c70000, 0x32c80000, 0x32c90000, 0x32ca0000,
 };
 static const uint64_t bank[] = {0x3e320000,0x3e720000,0x32920000,0x32c20000};
 unsigned found = 0, format_seen = 0, first_swap = 0, matches = 0;
 plj110_lk_active = plj110_lk_count = 0;
 plj110_lk_scan_engine = 0; plj110_lk_scan_engines = 0;
 plj110_lk_scan_pa = plj110_lk_next_pa = PLJ110_LK_FB;
 plj110_lk_canonical = canonical;
 if (!canonical) return 0;
 plj110_lk_blender1 = PLJ110_LK_MAP_IO(0x329c0000);
 plj110_lk_hw_blender = PLJ110_LK_MAP_IO(0x329d0000);
 plj110_lk_dsi = PLJ110_LK_MAP_IO(0x3e730000);
 if (!plj110_lk_dsi || (PLJ110_LK_READ(plj110_lk_dsi, 0x34) & 3)) return 0;
 for (unsigned i = 0; i < 4; i++) {
  plj110_lk_mutex[i] = PLJ110_LK_MAP_IO(bank[i]);
  if (!plj110_lk_mutex[i]) return 0;
 }
 for (unsigned id = 0; id < 8; id++) {
  unsigned mask = 0, single = 1;
  uint32_t mod0[4], mod1[4];
  for (unsigned b = 0; b < 4; b++) {
   unsigned o = id * 0x20;
   mod0[b] = PLJ110_LK_READ(plj110_lk_mutex[b], o + 0x34);
   mod1[b] = PLJ110_LK_READ(plj110_lk_mutex[b], o + 0x38);
   if (mod0[b] || mod1[b]) {
    mask |= 1u << b;
    if (PLJ110_LK_READ(plj110_lk_mutex[b], o + 0x30) & 7) single = 0;
   }
  }
  if (single && (mod1[1] & 1) && (mod0[2] & 0x18)) {
   matches++; plj110_lk_id = id; plj110_lk_mask = mask;
  }
 }
 if (matches != 1) return 0;
 for (unsigned i = 0; i < sizeof(engine) / sizeof(engine[0]); i++) {
  volatile uint32_t *p = PLJ110_LK_MAP_IO(engine[i]);
  uint64_t address;
  unsigned swap;
  if (!p) return 0;
  plj110_lk_engines[i] = p; plj110_lk_engine_pa[i] = engine[i];
  if (engine[i] == 0x32970000ULL && (PLJ110_LK_READ(p,0x20)&1) && (PLJ110_LK_READ(p,0x40)&1)) {
   uint64_t ba = PLJ110_LK_READ(p,0xf40) | ((uint64_t)(PLJ110_LK_READ(p,0xf4c)&15)<<32);
   if (ba >= PLJ110_LK_FB && ba < PLJ110_LK_FB + PLJ110_LK_RESERVE) {
    plj110_lk_hwcompose_engine = p; plj110_lk_hw_banner_pa = ba; plj110_lk_hw_pa = ba;
   }
  }
  if (!plj110_lk_layer(p, &address, &swap)) continue;
  if (format_seen && first_swap != swap) return 0;
  format_seen = 1; first_swap = swap;
  found |= address == PLJ110_LK_FB;
  if (address == PLJ110_LK_FB) { plj110_lk_scan_engine = p; plj110_lk_scan_engines++; }
  unsigned duplicate = 0;
  for (unsigned j = 0; j < plj110_lk_count; j++) duplicate |= plj110_lk_addresses[j] == address;
  if (duplicate) continue;
  if (plj110_lk_count == 4) return 0;
  plj110_lk_addresses[plj110_lk_count] = address;
  plj110_lk_buffers[plj110_lk_count] = address == PLJ110_LK_FB ? canonical : PLJ110_LK_MAP_FB(address);
  if (!plj110_lk_buffers[plj110_lk_count]) return 0;
  plj110_lk_count++;
 }
 /* Serial glyphs are black/white, so the accepted RGB swap needs no conversion. */
 plj110_lk_active = found && plj110_lk_count;
 return (int)plj110_lk_active;
}

/* -1: unavailable, 0: busy, 1: DSI start issued (not completion proof). */
static void plj110_lk_mirror(void) {
 /* Publish GUI writes before reading the canonical alias for mirroring. */
 PLJ110_LK_FENCE();
 for (unsigned i = 0; i < plj110_lk_count; i++) {
  if (plj110_lk_buffers[i] == plj110_lk_canonical) continue;
  for (unsigned j = 0; j < PLJ110_LK_BYTES / 4; j++) {
   plj110_lk_buffers[i][j] = plj110_lk_canonical[j];
   if (!(j & 0xffffu)) PLJ110_LK_PET();
  }
 }
 PLJ110_LK_FENCE();
}
/* Only slot 0 and slot 2, only with exactly one engine on slot 0 and one
 * accepted buffer (nothing to mirror), only while DSI is idle (every caller
 * checked DSI_INTSTA busy right before plj110_lk_start). */
static int plj110_lk_double_ok(void) {
 return plj110_lk_active && plj110_lk_scan_engine && plj110_lk_scan_engines == 1 && plj110_lk_count == 1;
}
/* Centred zero-copy geometry (vendor mtk_disp_ovl_exdma.c semantics):
 * OFFSET is the destination offset, SRC_SIZE the layer size, ROI stays
 * panel-sized. EXDMA3 L0 1254x2760 at dst_x=1, bound BLENDER1 mirrors
 * SRC_SIZE/OFFSET/CLIP at the same offsets (its pitch at 0x208 is
 * unchanged). Written with the address flip, DSI idle, before start;
 * slot targets restore 1256x2760 at dst_x=0. Only when the accepted
 * scan engine really is EXDMA3 (0x32960000, LK chain). */
static void plj110_lk_surface_geometry(int centered) {
 if (!plj110_lk_scan_engine || !plj110_lk_blender1) return;
 unsigned i;
 for (i = 0; i < 13; i++) if (plj110_lk_engines[i] == plj110_lk_scan_engine) break;
 if (i == 13 || plj110_lk_engine_pa[i] != 0x32960000ULL) return;
 if (centered == plj110_lk_surface_centered) return;
 uint32_t size = centered ? (2760u << 16) | 1254u : (2760u << 16) | 1256u;
 uint32_t offset = centered ? 1u : 0u;
 PLJ110_LK_WRITE(plj110_lk_scan_engine, 0x48, size);
 PLJ110_LK_WRITE(plj110_lk_scan_engine, 0x44, offset);
 PLJ110_LK_WRITE(plj110_lk_scan_engine, 0x4c, 0);
 PLJ110_LK_WRITE(plj110_lk_blender1, 0x48, size);
 PLJ110_LK_WRITE(plj110_lk_blender1, 0x44, offset);
 PLJ110_LK_WRITE(plj110_lk_blender1, 0x4c, 0);
 PLJ110_LK_FENCE();
 plj110_lk_surface_centered = centered;
}
static void plj110_lk_retarget(uint64_t pa) {
 int surface = pa != 0 && pa == plj110_lk_next_surface_pa;
 if (!surface && pa != PLJ110_LK_FB && pa != PLJ110_LK_SLOT2 && pa != PLJ110_LK_SLOT3) pa = PLJ110_LK_FB;
 if (!plj110_lk_scan_engine) { if (surface) plj110_lk_next_surface_pa = 0; return; }
 if (pa != PLJ110_LK_FB && !plj110_lk_double_ok()) return;
 if (plj110_lk_hwcompose_engine && plj110_lk_hw_blender && plj110_lk_hw_banner_pa) {
  uint64_t opa = (surface && plj110_lk_next_hw_pa) ? plj110_lk_next_hw_pa : plj110_lk_hw_banner_pa;
  int hw = opa != plj110_lk_hw_banner_pa;
  uint32_t osize = hw ? (2760u<<16)|1254u : (2760u<<16)|1256u;
  uint32_t ooff = hw ? 1u : 0u;
  uint32_t opitch = hw ? 5120u : 5024u;
  if (opa != plj110_lk_hw_pa || hw) {
   PLJ110_LK_WRITE(plj110_lk_hwcompose_engine,0x48,osize);
   PLJ110_LK_WRITE(plj110_lk_hwcompose_engine,0x44,ooff);
   PLJ110_LK_WRITE(plj110_lk_hwcompose_engine,0x4c,0);
   PLJ110_LK_WRITE(plj110_lk_hwcompose_engine,0x2f4,(PLJ110_LK_READ(plj110_lk_hwcompose_engine,0x2f4)&~0x1000ffffu)|opitch);
   PLJ110_LK_WRITE(plj110_lk_hwcompose_engine,0x300,0x1ffu);
   PLJ110_LK_WRITE(plj110_lk_hwcompose_engine,0xf40,(uint32_t)opa);
   PLJ110_LK_WRITE(plj110_lk_hwcompose_engine,0xf4c,(PLJ110_LK_READ(plj110_lk_hwcompose_engine,0xf4c)&~15u)|(uint32_t)((opa>>32)&15u));
   PLJ110_LK_WRITE(plj110_lk_hw_blender,0x48,osize);
   PLJ110_LK_WRITE(plj110_lk_hw_blender,0x44,ooff);
   PLJ110_LK_WRITE(plj110_lk_hw_blender,0x4c,0);
   PLJ110_LK_WRITE(plj110_lk_hw_blender,0x208,(PLJ110_LK_READ(plj110_lk_hw_blender,0x208)&~0x0100ffffu)|opitch);
   PLJ110_LK_WRITE(plj110_lk_hw_blender,0x200,0x10ffu);
   PLJ110_LK_FENCE();
   plj110_lk_hw_pa = opa;
  }
 }
 plj110_lk_next_hw_pa = 0;
 plj110_lk_surface_geometry(surface && plj110_lk_next_surface_centered);
 if (pa == plj110_lk_scan_pa) { if (surface) plj110_lk_next_surface_pa = 0; return; }
 PLJ110_LK_WRITE(plj110_lk_scan_engine, 0xf40, (uint32_t)pa);
 PLJ110_LK_WRITE(plj110_lk_scan_engine, 0xf4c, (PLJ110_LK_READ(plj110_lk_scan_engine, 0xf4c) & ~15u) | (uint32_t)((pa >> 32) & 15u));
 PLJ110_LK_FENCE();
 plj110_lk_scan_pa = pa;
 if (surface) plj110_lk_next_surface_pa = 0;
}
static void plj110_lk_start(void) {
 for (unsigned b = 0; b < 4; b++)
  if (plj110_lk_mask & (1u << b)) PLJ110_LK_WRITE(plj110_lk_mutex[b], 0x20 + plj110_lk_id * 0x20, 1);
 PLJ110_LK_WRITE(plj110_lk_dsi, 0, 0);
 PLJ110_LK_WRITE(plj110_lk_dsi, 0, 1);
 PLJ110_LK_FENCE();
}
static int
plj110_lk_present(void)
{
 if (!plj110_lk_active) return -1;
 if (__atomic_exchange_n(&plj110_lk_submit_lock, 1u, __ATOMIC_ACQUIRE)) return 0;
 int result = 0;
 if (plj110_lk_gui_armed || (PLJ110_LK_READ(plj110_lk_dsi, 0x0c) & 0x80000000u)) goto out;
 plj110_lk_mirror();
 if (PLJ110_LK_READ(plj110_lk_dsi, 0x0c) & 0x80000000u) goto out;
 plj110_lk_retarget(PLJ110_LK_FB);   /* the console draws into the canonical slot */
 plj110_lk_start();
 result = 1;
out:
 __atomic_store_n(&plj110_lk_submit_lock, 0u, __ATOMIC_RELEASE);
 return result;
}

#ifndef PLJ110_LK_NOW
#define PLJ110_LK_NOW() mach_absolute_time()
#endif
#ifndef PLJ110_LK_TE_BUDGET
static uint64_t plj110_lk_te_budget(void) {
 uint64_t ticks;
 nanoseconds_to_absolutetime(480000ULL, &ticks);
 return ticks;
}
#define PLJ110_LK_TE_BUDGET() plj110_lk_te_budget()
#endif
/* GUI-only two-phase trigger. Stock MT6993 mtk_drm_crtc.c clears EVENT_TE
 * then waits for a new TE before enabling mutex/DSI. DSI_INTSTA bit2 is
 * TE_RDY; mtk_dsi.c IRQ handler acknowledges W0C status with ~status.
 * First call mirrors the completed frame and discards stale TE; later
 * workloop timer calls poll without holding the GPU owner or spinning.
 * No interrupt mask, TE routing, DCS, PHY or panel mode is reprogrammed. */
static int plj110_lk_gui_step(void) {
 if (!plj110_lk_active) return -1;
 if (__atomic_exchange_n(&plj110_lk_submit_lock, 1u, __ATOMIC_ACQUIRE)) return 0;
 int result=0;
 static uint64_t last_clear;
 uint64_t before_read=PLJ110_LK_NOW();
 uint32_t status=PLJ110_LK_READ(plj110_lk_dsi,0x0c);
 if(status==0xffffffffu){result=-1;goto out;}
 if(status&0x80000000u)goto out;
 if(!plj110_lk_gui_armed) {
  plj110_lk_mirror();
  last_clear=PLJ110_LK_NOW();
  PLJ110_LK_WRITE(plj110_lk_dsi,0x0c,~(1u<<2));
  PLJ110_LK_FENCE();
  plj110_lk_gui_armed=1;
  goto out;
 }
 /* TE_RDY is sticky. Bound its age from the last actual clear sample,
  * including missed lock/busy polls. r2194: 8298 us period - 7813 us push.
  * Keep the same frame armed and the original workloop timeout on a miss. */
 if(!(status&(1u<<2))){last_clear=before_read;goto out;}
 if(PLJ110_LK_NOW()-last_clear > PLJ110_LK_TE_BUDGET()) {
  last_clear=before_read;
  PLJ110_LK_WRITE(plj110_lk_dsi,0x0c,~(1u<<2));
  PLJ110_LK_FENCE();
  goto out;
 }
 plj110_lk_retarget(plj110_lk_next_pa);
 plj110_lk_start();
 plj110_lk_gui_armed=0;
 result=1;
out:
 __atomic_store_n(&plj110_lk_submit_lock,0u,__ATOMIC_RELEASE);
 return result;
}
/* Consume at most one fresh TE_RDY while no GUI START is pending. The switch
 * state machine uses two of these to prove that the panel kept advancing
 * after canonical slot 0 was restored. The return value proves TE activity,
 * not scan-out or transfer completion. */
static int plj110_lk_gui_te_poll(void) {
 if (!plj110_lk_active) return -1;
 if (__atomic_exchange_n(&plj110_lk_submit_lock, 1u, __ATOMIC_ACQUIRE)) return 0;
 int result = 0;
 uint32_t status = PLJ110_LK_READ(plj110_lk_dsi, 0x0c);
 if (status == 0xffffffffu) result = -1;
 else if (status & (1u << 2)) {
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x0c, ~(1u << 2));
  PLJ110_LK_FENCE();
  result = 1;
 }
 __atomic_store_n(&plj110_lk_submit_lock, 0u, __ATOMIC_RELEASE);
 return result;
}
/* Panel DCS long write (brightness, DCS 0x51) between frames.
 * Stock mtk_dsi_host_send_cmd: wait idle, write CMDQ0.. + CMDQ_SIZE|SIZE_SEL,
 * DSI_START 0->1->0, wait idle. Stock re-writes CMDQ0=0x002c3909/SIZE=1 before
 * every frame trigger (mtk_dsi.c cmd-mode trigger); plj110_lk_start does not, it
 * reuses LK's values, so CMDQ0/1, CMDQ_CON (+0x44) and RX_CON (+0xa0) are
 * restored before the submit lock is released. LP only (config LONG, no
 * HSTX): pan36 lit the glass this way, pan35's HS variant got SoT errors.
 * Readback (optional) is the shim's verified V2 DCS read of 0x52 and 0x0A.
 * Returns 1 sent, 0 busy (frame in flight or lock held; retry), -1 unavailable,
 * -2 sent but BUSY never cleared. rd = raw 0x52 read word, raw 0x0A read
 * word ([7:0] DI, [15:8] data0, [23:16] data1), saved CMDQ0, saved CMDQ_CON. */
#ifndef PLJ110_LK_DELAY_US
#define PLJ110_LK_DELAY_US(us) delay(us)
#endif
static int plj110_lk_wait_idle(unsigned us) {
 for (unsigned t = 0; t < us / 50; t++) {
  if (!(PLJ110_LK_READ(plj110_lk_dsi, 0x0c) & 0x80000000u)) return 1;
  PLJ110_LK_DELAY_US(50);
 }
 return !(PLJ110_LK_READ(plj110_lk_dsi, 0x0c) & 0x80000000u);
}
static void plj110_lk_kick(uint32_t size) {
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x44, (PLJ110_LK_READ(plj110_lk_dsi, 0x44) & ~(0x3ffu | 0x8000u)) | size | 0x8000u);
 PLJ110_LK_FENCE();
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x00, 0);
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x00, 1);
 PLJ110_LK_FENCE();
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x00, 0);
}
static uint32_t plj110_lk_dcs_read(uint8_t cmd, uint8_t ret) {
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x0c, ~1u);                       /* clear LPRX_RD_RDY only */
 PLJ110_LK_WRITE(plj110_lk_dsi, 0xa0, PLJ110_LK_READ(plj110_lk_dsi, 0xa0) | 1u); /* RX_DATA_SRAM_MODE */
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x400, ((uint32_t)ret << 16) | (0x37u << 8));
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x404, ((uint32_t)cmd << 16) | (0x06u << 8) | 0x4u);
 plj110_lk_kick(2);
 for (unsigned t = 0; t < 200 && !(PLJ110_LK_READ(plj110_lk_dsi, 0x0c) & 1u); t++) PLJ110_LK_DELAY_US(100);
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x0c, ~1u);
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x44, (PLJ110_LK_READ(plj110_lk_dsi, 0x44) & ~0x70000u) | 0x30000u);
 uint32_t w = PLJ110_LK_READ(plj110_lk_dsi, 0x5fc);
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x44, PLJ110_LK_READ(plj110_lk_dsi, 0x44) & ~0x70000u);
 PLJ110_LK_WRITE(plj110_lk_dsi, 0xb4, PLJ110_LK_READ(plj110_lk_dsi, 0xb4) | 1u); /* RACK */
 (void)plj110_lk_wait_idle(20000);
 return w;                 /* [7:0] response DI, [15:8] data0, [23:16] data1 */
}
static int plj110_lk_dcs_long(const uint8_t *data, unsigned len, int readback, uint32_t rd[4]) {
 if (!plj110_lk_active || len < 3 || len > 8) return -1;
 if (__atomic_exchange_n(&plj110_lk_submit_lock, 1u, __ATOMIC_ACQUIRE)) return 0;
 int result = 0;
 uint32_t status = PLJ110_LK_READ(plj110_lk_dsi, 0x0c);
 if (status == 0xffffffffu) { result = -1; goto out; }
 if (status & 0x80000000u) goto out;      /* frame in flight */
 {
  uint32_t q0 = PLJ110_LK_READ(plj110_lk_dsi, 0x400), q1 = PLJ110_LK_READ(plj110_lk_dsi, 0x404);
  uint32_t q2 = PLJ110_LK_READ(plj110_lk_dsi, 0x408), con = PLJ110_LK_READ(plj110_lk_dsi, 0x44);
  uint32_t rx = PLJ110_LK_READ(plj110_lk_dsi, 0xa0);
  uint32_t words = (len + 3) / 4;
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x400, 0);
  for (unsigned w = 0; w < words; w++) {
   uint32_t v = 0;
   for (unsigned b = 0; b < 4 && w * 4 + b < len; b++) v |= (uint32_t)data[w * 4 + b] << (b * 8);
   PLJ110_LK_WRITE(plj110_lk_dsi, 0x404 + w * 4, v);
  }
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x400, ((uint32_t)len << 16) | (0x39u << 8) | 0x2u);
  plj110_lk_kick(1 + words);
  result = plj110_lk_wait_idle(20000) ? 1 : -2;
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x0c, ~2u);     /* ack CMD_DONE only; TE_RDY untouched */
  if (rd) {
   rd[0] = rd[1] = 0; rd[2] = q0; rd[3] = con;
   if (readback && result == 1) {
    rd[0] = plj110_lk_dcs_read(0x52, 2);
    rd[1] = plj110_lk_dcs_read(0x0a, 1);
    PLJ110_LK_WRITE(plj110_lk_dsi, 0x0c, ~2u);
   }
  }
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x400, q0);
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x404, q1);
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x408, q2);
  PLJ110_LK_WRITE(plj110_lk_dsi, 0xa0, rx);
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x44, con);
  PLJ110_LK_FENCE();
 }
out:
 __atomic_store_n(&plj110_lk_submit_lock, 0u, __ATOMIC_RELEASE);
 return result;
}
/*
 * Panel refresh measurement and switch (2026-11-05). The panel is a command-
 * mode AMOLED (ac287, oplus panel-ac287-p-7-a0020-dsi-cmd.dtsi): it refreshes
 * from its own GRAM at the rate LK selected and raises TE once per refresh;
 * content only changes when we push a frame after TE. Nothing here touches
 * PHY/PLL/DSC/route; the switch is the stock oplus "dsi-timing-switch-command"
 * DCS sequence (FF 5A A5 00 long, then short 60 xx and 7D xx), sent LP like
 * the verified brightness path, between frames, CMDQ/CON/RX restored after.
 */
static int plj110_lk_send_raw(uint32_t header, const uint8_t *payload, unsigned len) {
 unsigned words = (len + 3) / 4;
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x400, 0);
 for (unsigned w = 0; w < words; w++) {
  uint32_t v = 0;
  for (unsigned b = 0; b < 4 && w * 4 + b < len; b++) v |= (uint32_t)payload[w * 4 + b] << (b * 8);
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x404 + w * 4, v);
 }
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x400, header);
 plj110_lk_kick(1 + words);
 int ok = plj110_lk_wait_idle(20000);
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x0c, ~2u);      /* ack CMD_DONE only; TE_RDY untouched */
 return ok;
}
/* hz 120/90/60 -> 1 sent, 0 busy (retry), -1 unavailable/bad rate, -2 a packet never went idle. */
static int plj110_lk_panel_rate(unsigned hz) {
 uint8_t c60, c7d;
 if (hz == 120) { c60 = 0x00; c7d = 0x00; }
 else if (hz == 90) { c60 = 0x03; c7d = 0x01; }
 else if (hz == 60) { c60 = 0x04; c7d = 0x01; }
 else return -1;
 if (!plj110_lk_active) return -1;
 if (__atomic_exchange_n(&plj110_lk_submit_lock, 1u, __ATOMIC_ACQUIRE)) return 0;
 int result = 0;
 uint32_t status = PLJ110_LK_READ(plj110_lk_dsi, 0x0c);
 if (status == 0xffffffffu) { result = -1; goto out; }
 if ((status & 0x80000000u) || plj110_lk_gui_armed) goto out;
 {
  uint32_t q0 = PLJ110_LK_READ(plj110_lk_dsi, 0x400), q1 = PLJ110_LK_READ(plj110_lk_dsi, 0x404);
  uint32_t q2 = PLJ110_LK_READ(plj110_lk_dsi, 0x408), con = PLJ110_LK_READ(plj110_lk_dsi, 0x44);
  uint32_t rx = PLJ110_LK_READ(plj110_lk_dsi, 0xa0);
  static const uint8_t unlock[4] = {0xff, 0x5a, 0xa5, 0x00};
  result = 1;
  if (!plj110_lk_send_raw((4u << 16) | (0x39u << 8) | 0x2u, unlock, 4)) result = -2;
  /* DCS short write, 1 parameter: type0 word = param<<24 | cmd<<16 | DT 0x15<<8. */
  if (result == 1 && !plj110_lk_send_raw(((uint32_t)c60 << 24) | (0x60u << 16) | (0x15u << 8), 0, 0)) result = -2;
  if (result == 1 && !plj110_lk_send_raw(((uint32_t)c7d << 24) | (0x7du << 16) | (0x15u << 8), 0, 0)) result = -2;
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x400, q0);
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x404, q1);
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x408, q2);
  PLJ110_LK_WRITE(plj110_lk_dsi, 0xa0, rx);
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x44, con);
  PLJ110_LK_FENCE();
 }
out:
 __atomic_store_n(&plj110_lk_submit_lock, 0u, __ATOMIC_RELEASE);
 return result;
}
/* Ground truth for the panel rate: timestamps of 5 consecutive fresh TE_RDY
 * events (te[0..4]) and of one real frame push (DSI_START right after te[4]
 * until DSI busy clears, xfer[0..1]). Re-pushes the current canonical frame.
 * timeout = absolute-time ticks allowed per wait. 1 ok, 0 busy, -1 unavailable,
 * -2 TE timeout, -3 transfer timeout. Spins (bounded) with the submit lock. */
static int plj110_lk_panel_measure(uint64_t timeout, uint64_t te[5], uint64_t xfer[2]) {
 if (!plj110_lk_active) return -1;
 if (__atomic_exchange_n(&plj110_lk_submit_lock, 1u, __ATOMIC_ACQUIRE)) return 0;
 int result = 0;
 uint32_t status = PLJ110_LK_READ(plj110_lk_dsi, 0x0c);
 if (status == 0xffffffffu) { result = -1; goto out; }
 if ((status & 0x80000000u) || plj110_lk_gui_armed) goto out;
 plj110_lk_mirror();
 PLJ110_LK_WRITE(plj110_lk_dsi, 0x0c, ~(1u << 2));
 PLJ110_LK_FENCE();
 result = 1;
 for (unsigned i = 0; i < 5 && result == 1; i++) {
  uint64_t begin = PLJ110_LK_NOW();
  while (!(PLJ110_LK_READ(plj110_lk_dsi, 0x0c) & (1u << 2))) {
   if (PLJ110_LK_NOW() - begin > timeout) { result = -2; break; }
  }
  te[i] = PLJ110_LK_NOW();
  PLJ110_LK_WRITE(plj110_lk_dsi, 0x0c, ~(1u << 2));
  PLJ110_LK_FENCE();
  PLJ110_LK_PET();
 }
 if (result == 1) {
  xfer[0] = PLJ110_LK_NOW();
  plj110_lk_start();
  while (PLJ110_LK_READ(plj110_lk_dsi, 0x0c) & 0x80000000u) {
   if (PLJ110_LK_NOW() - xfer[0] > timeout) { result = -3; break; }
  }
  xfer[1] = PLJ110_LK_NOW();
 }
out:
 __atomic_store_n(&plj110_lk_submit_lock, 0u, __ATOMIC_RELEASE);
 return result;
}
static int plj110_lk_gui_disarm(void) {
 if(__atomic_exchange_n(&plj110_lk_submit_lock,1u,__ATOMIC_ACQUIRE))return 0;
 plj110_lk_gui_armed=0;
 __atomic_store_n(&plj110_lk_submit_lock,0u,__ATOMIC_RELEASE);
 return 1;
}

#endif
