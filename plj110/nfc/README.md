# NFC read-card (CoreNFC/NDEF) — status 2026-12-17

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

> **状态更新 · 2026-12-18 r2156（未通）：** SN220T 接线已进内核并上机，引脚/时钟正常，但 CORE_RESET 写失败 errno=6，CoreNFC 读卡未通；不做 Apple Pay/eSE。下文为 bring-up 记录。

Root cause / blocker: board DT overlay is not in .local trees.
mt6993.dts nfc node is empty; vendor drivers offer nq330 (nxp,pn553),
sn_nci, thn31 with different transport/fw flows. Chip+bus+IRQ/EN GPIO
must be read from the device DT (Android /proc/device-tree or dtbo)
before kernel I2C wiring; guessing wastes the whole chain.

Landed: nci.h/nci.c pure NCI packet layer (CORE_RESET/INIT,
RF_DISCOVER, tag NDEF read framing) + host test. No kernel wiring yet.
Next: 1) dump device DT nfc node 2) kernel I2C+IRQ+EN using
PLJ110MT6993I2C1 pattern, CORE_RESET response logged 3) nfcd bridge
(CoreNFC only; Apple Pay/eSE out of scope, not faked).

Update 2026-12-18: chip SN220T confirmed (persist.sys.nfc.chip_name).
Wiring identical across all mt6993 sn220 dtsi: i2c14/0x28 400kHz,
IRQ213 VEN19 CLKREQ18 VBAT15, eSE spi5. Constants in sn220.h.
Blocker now: generic MT I2C14 transport (plj110 only has audio I2C6 +
camera FIFO pattern) + GPIO213/19 control + nfcd bridge DSC check.

Update 2026-12-18b: sn220_transport.h landed (VEN19 sequence, IRQ213
poll, CORE_RESET/INIT over abstract I2C callbacks) + test_sn220.c
host PASS (SDK shim). Kernel glue pattern: GPIO base 0x1002d000
cam_pin_bit, MT6991 FIFO cam_bus_transfer_n (16B).
REMAINING BLOCKER: I2C14 MMIO base/gate/clock/pin-mux not in repo or
.local dtsi (only &i2c14 label); capture from live Android DT reg.
Glue fail-closed base==0. nfcd DSC check pending; CoreNFC only.

Update 2026-12-18c: I2C14 base found in live DT already on Mac
(.local/plj110/modem/live.dtb, 3466 nodes): /aliases i2c14 =
/soc/i2c@162c0000, reg 0x162c0000/0x40000 + APDMA 0x16510000/0x10000,
SPI 286 (INTID 318), SCL/SDA GPIO182/183, 400kHz, child nq@28
nxp,sn-nci with irq/ven/clkreq/vbat 213/19/18/15. Clocks: main
imp_iic_wrap@16300000 id5, dma peri_cfg_ao@16640000 id0x36;
i2c-clock-info gate 0x16300e00 bit3. Constants landed in sn220.h +
host-test asserts. Remaining before kernel glue runs: clock-enable
sequence for imp_iic_wrap id5, GPIO182/183 pinmux mode (no pinctrl
node in DT), APDMA path for NCI packets >16B FIFO, nfcd DSC check.

Update 2026-12-18d: kernel glue plj110_nfc.c wired (overlay+ufs init, plj110_nfc=0 off): I2C14 gate bit3 CLR at wrap+0xe04 (camera-proven), pinmux snapshot 182/183 fail-closed if mode>1 else mode1, VEN19/IRQ213, FIFO CORE_RESET/INIT probe logging. APDMA plan plj110_nfc_i2c14.h (regs/con/slave, >16B) host-tested, NOT enabled until FIFO rsp device-proven (needs DMA buffer+cache). nfcd DSC: com.apple.nfcd + hwmanager + tagreading assertion present; bridge = next layer after CORE_INIT rsp, CoreNFC only.

Update 2026-12-20 (night, not device-verified): r2175 log root-caused
CORE_RESET errno=6 (ENXIO = STAT ACKERR/HS_NACK): pinmux was already
scl182=1 sda183=1 ven19=0 irq213=0 and gate bit3 cleared, but
timing=0/multi=0 (LK never initializes I2C14) and the probe used XNU
delay() as milliseconds (VEN edges 10us vs 15ms spec / 20ms Android
sn_nci, STAT poll 100us vs vendor 50ms); IMPC parent clock was also
never checked. Fix landed in plj110_nfc.c/plj110_nfc_i2c14.h: parent
FENC/PDN check+enable-if-siblings-gated, vendor init_hw soft reset +
checked <=98kHz standard-mode timing (DT 400kHz retime after proof),
VEN 1->0->1 20ms edges (retry 50ms), CORE_RESET RSP+NTF read, 10ms
rsp flush, 2s IRQ timeout, terminal STAT preserved in logs, CLKREQ/
VBAT logged not driven (Android driver does not drive VBAT). Host
tests: test_nci.c, test_sn220.c, test_i2c14.c. Next: integrator
build, flash, check PLJ110 NFC log lines; nfcd/CoreNFC bridge only
after CORE_INIT rsp on device. No Apple Pay/eSE.
