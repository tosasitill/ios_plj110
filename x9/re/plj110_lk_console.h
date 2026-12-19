/* PLJ110 inherited LK command-mode scanout. Included only by pe_serial.c.
 * All addresses/fields match the owner-verified pan50/51 shim path.
 * Preserve CLK/PHY/DSC/route/mutex configuration; writes are EN and START only.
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
 plj110_lk_canonical = canonical;
 if (!canonical) return 0;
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
  if (!plj110_lk_layer(p, &address, &swap)) continue;
  if (format_seen && first_swap != swap) return 0;
  format_seen = 1; first_swap = swap;
  found |= address == PLJ110_LK_FB;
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

static void
plj110_lk_present(void)
{
 if (!plj110_lk_active || (PLJ110_LK_READ(plj110_lk_dsi, 0x0c) & 0x80000000u)) return;
 /* Copy from the NC canonical mapping: no cached shadow flush is needed.
  * Keep watchdog alive even if serial output has interrupts masked. */
 for (unsigned i = 0; i < plj110_lk_count; i++) {
  if (plj110_lk_buffers[i] == plj110_lk_canonical) continue;
  for (unsigned j = 0; j < PLJ110_LK_BYTES / 4; j++) {
   plj110_lk_buffers[i][j] = plj110_lk_canonical[j];
   if (!(j & 0xffffu)) PLJ110_LK_PET();
  }
 }
 PLJ110_LK_FENCE();
 if (PLJ110_LK_READ(plj110_lk_dsi, 0x0c) & 0x80000000u) return;
 for (unsigned b = 0; b < 4; b++)
  if (plj110_lk_mask & (1u << b)) PLJ110_LK_WRITE(plj110_lk_mutex[b], 0x20 + plj110_lk_id * 0x20, 1);
 PLJ110_LK_WRITE(plj110_lk_dsi, 0, 0);
 PLJ110_LK_WRITE(plj110_lk_dsi, 0, 1);
 PLJ110_LK_FENCE();
}
#endif
