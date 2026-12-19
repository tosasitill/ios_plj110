#!/usr/bin/env python3
"""PLJ110 Apple Device Tree for the PLJ110 xnu-8796 kernel; no UEFI sidecar.

Experimental eight-CPU topology. UFS, DSC/DSI, GPU and input are deliberately
not described as supported drivers: their MT6789 sequences do not apply here.
"""
import argparse
import hashlib
import os
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from shared import adt
from bluetooth_vendor import d93_local_address
from nvram_proxy import chosen_properties as nvram_chosen_properties
from product_identity import (product_properties, serial_property, model_properties,
                              COMPATIBILITY_PRODUCT, COMPATIBILITY_BOARD,
                              D93_PRODUCT, D93_BOARD, D93_TARGET)

PHYS_BASE = 0x140000000
MEM_SIZE = 0x20000000
# Both ranges appear in the supplied and live PLJ110 iomem/FDT captures.
# large4g is experimental: the active hardware baseline remains legacy512.
RAM_WINDOWS = {"legacy512": (PHYS_BASE, MEM_SIZE),
               "large4g": (0x200000000, 0x100000000),
               "large5g": (0x200000000, 0x13e000000),
               "segmented8g": (0x100000000, 0x27fa00000)}
SOC_BASE = 0x00400000
GICD, GICD_SIZE = 0x06800000, 0x40000
GICR, GICR_SIZE = 0x06880000, 0x200000
FB, FB_SIZE = 0xfc910000, 0x3660000
FB_W, FB_H, FB_STRIDE = 1256, 2760, 5120
# Display presented to iOS (IOMobileFramebuffer reads disp0 canvas-*). 1254x2760
# is exactly 418x920 pt @3x: CoreAnimation and text rasterise on the panel grid,
# vertical output is 1:1, and the two remaining columns are edge-clamped. The
# 20H392 PHUIConfiguration switch has no 2760 arm (it falls through with the
# product-type constant in x8), so the UI bridge forces its D22 style 4.
# The pixel-centre layout uses the same native canvas. plj110_fill=0 restores the
# D22 canvas. Keep these equal to PLJ110DisplayGeometry.h and its host regression.
CANVAS_W, CANVAS_H = 1254, 2760
D22_CANVAS_W, D22_CANVAS_H = 1125, 2436
D93_CANVAS = (1206, 2622)  # iOS 27 24A446 D93 (iPhone 16 Pro) canvas; selected by d93
TIMEBASE = 1000000000  # captured arm,armv8-timer clock-frequency; override if needed


def d93_display(kernel):
    """Recognize the compiled APFS framebuffer, not a runtime layout switch.

    Returns (is_d93, native_canvas). Older kernels have no D93 marker.
    Refuse conflicting sizes instead of letting HID and disp0 disagree.
    """
    stock = b'PLJ110 DISPLAY FILL: D93 1206x2622' in kernel
    native = b'PLJ110 DISPLAY FILL: D93 1254x2760' in kernel
    if stock and native:
        raise ValueError('conflicting D93 canvas markers')
    if not (stock or native) and b'PLJ110 DISPLAY FILL: D93 ' in kernel:
        raise ValueError('unrecognized D93 canvas size')
    return stock or native, native


def u32(*v):
    return struct.pack('<%dI' % len(v), *v)


def u64(*v):
    return struct.pack('<%dQ' % len(v), *v)


def cstr(s):
    return s.encode() + b'\0'


def node(name, props=(), children=()):
    n = adt.Node()
    n.props = [('name', 0, cstr(name))] + [(k, 0, v) for k, v in props]
    n.children = list(children)
    return n


def build(seed=None, timebase=TIMEBASE, console_base=0, console_size=0, ram_window="legacy512", wlan=False,
          baseband=False, torch=False, haptic=False, bluetooth=False, als=False, camera=False, island=False, fill=True,
          d93=False, d93_native=False):
    if d93_native and not (d93 and fill):
        raise ValueError('D93 native canvas requires D93 and plj110_fill=1')
    if ram_window not in RAM_WINDOWS:
        raise ValueError("unknown captured PLJ110 RAM window")
    phys_base, mem_size = RAM_WINDOWS[ram_window]
    if not 0 < timebase <= 0xffffffff:
        raise ValueError('timebase must fit an ADT u32')
    if bool(console_base) != bool(console_size):
        raise ValueError('console-base and console-size must be given together')
    if console_base and (console_base & 3 or console_size < 16 or
                         console_base < 0xaec00000 or
                         console_base + console_size > 0xaef10000):
        raise ValueError('console zone must be aligned and inside the captured pstore carveout')
    # XNU 12377 arm64 requests 4 * SHA512 = 256 bytes (prng_random.c
    # BOOTLOADER_ENTROPY_REQUEST_SIZE) and panics on less; 8796 reads 64.
    seed = seed if seed is not None else os.urandom(256)
    if len(seed) not in (64, 256):
        raise ValueError('random seed must contain 64 or 256 bytes')
    handles = iter(range(1, 100))
    ph = lambda: ('AAPL,phandle', u32(next(handles)))
    board_props = [
        ('plj110-gicd', u64(GICD)), ('plj110-gicr', u64(GICR)),
        ('plj110-wdt-restart', u64(0x1c010008)),
    ]
    if console_base:
        board_props += [('plj110-console-base', u64(console_base)),
                        ('plj110-console-size', u32(console_size))]
    chosen = node('chosen', [ph(),
        ('dram-base', u64(phys_base)), ('dram-size', u64(mem_size)),
        ('plj110-ram-map', bytes(2064)),
        ('plj110-gpu-handoff', bytes(64)),  # populated only after live LK FDT verification
        ('plj110-mt6993-eint', bytes(464)),  # LK EINT matrix; no mask/ACK or ownership
        ('plj110-mt6379-route', bytes(48)),  # LK IRQ topology only; no EINT or PMIC ownership
        ('plj110-sc8547d-route', bytes(32)),  # LK main/slave topology; no bus, PHY or pump ownership
        ('plj110-vcp-handoff', bytes(128)),  # topology/layout, never firmware READY/ownership
        ('plj110-scp-handoff', bytes(512)),  # v2 layout only; never firmware READY
        ('plj110-gps-handoff', bytes(64)),  # consys/HIF layout only, not MCU ownership/READY
        ('plj110-mic-dma-handoff', bytes(64)),  # ABI retained, zero: audio loader removed
        ('plj110-camera-calibration', bytes(32)),  # only this boot's CSI0/3 LK devinfo words
        ('plj110-camera-irq-layout', bytes(64)),  # live GIC4 topology only, never IRQ/DMA ownership
        ('plj110-camera-smmu-policy', bytes(32)),  # live MM/SID80 TCU policy, no hardware grant
        ('plj110-camera-smmu-irq', bytes(32)),  # live MM SMMU combined IRQ topology only
        ('plj110-adsp-audio-irq', bytes(32)),  # ABI retained, zero: no audio IRQ topology grant
        ('plj110-adsp-handoff', bytes(256)),  # ABI retained, zero: no DSP shared-memory grant
        ('plj110-lk-wifi-dt', bytes(16384)),  # shim fdt_wifi_dump.c: read-only Wi-Fi DT facts as text
        ('random-seed', seed), ('debug-enabled', u32(1)),
        ('firmware-version', cstr('plj110-direct-shim')),
        ('system-firmware-version', cstr('plj110-direct-shim')),
        ('boot-manifest-hash', hashlib.sha384(b'plj110 direct shim manifest').digest()),
        ('crypto-hash-method', cstr('sha2-384')),
        ('display-scale', u32(3)),
        ('unique-chip-id', u64(0x5839000000000001)),  # synthetic, not a hardware ECID
        ('chip-id', u32(0x8015)),
        ('certificate-production-status', u32(0)),
        ('effective-production-status-ap', u32(0)),
        ('certificate-security-mode', u32(1)),
        ('effective-security-mode-sep', u32(1)),
        # Bootstrap policy metadata from dali's matching iOS16 profile.
        # These are software boot inputs, not device fuses or attestation.
        ('mix-n-match-prevention-status', u32(0)),
        ('effective-security-mode-ap', u32(1)),
        ('amfi-only-platform-code', u32(0)),
        ('protected-data-access', u32(1)),
        ('amfi-allows-trust-cache-load', u32(0)),
    ] + board_props + nvram_chosen_properties(), [node('memory-map', [ph()]),
                     node('asmb', [ph(), ('lp-sip0', u64(0x6f)), ('lp-sip1', u32(1))]),
                     node('manifest-properties', [ph(), ('BNCH', bytes(48))])])
    # Flatten hardware clusters into PLJ110's one scheduler cluster. Physical
    # MPIDRs come from the captured running device FDT, not the node names.
    # XNU is built with MAX_CPU_CLUSTERS=1 (no __AMP__), so cluster-id and
    # cluster-type stay 0. The real Dimensity 9500 split (1+3+4: cpu0-3
    # C1-Pro, cpu4-6 C1-Premium, cpu7 C1-Ultra = cpufreq-hw domains 0/1/2)
    # is published as plj110-cluster / plj110-core and used by the PLJ110 governor.
    plj110_cluster = (0, 0, 0, 0, 1, 1, 1, 2)
    plj110_core = ('C1-Pro', 'C1-Premium', 'C1-Ultra')
    cpu_nodes = []
    for i, mpidr in enumerate((0x000,0x100,0x200,0x300,0x400,0x500,0x600,0x700)):
        cpu_nodes.append(node(f'cpu{i}', [ph(), ('device_type', cstr('cpu')),
            ('compatible', cstr('ARM,v8') + cstr('qcom,kryo470')),
            ('reg', u32(mpidr)), ('cpu-id', u32(i)), ('cluster-id', u32(0)),
            ('cluster-type', u32(0)), ('die-cluster-id', u32(0)),
            ('cluster-core-id', u32(i)), ('l2-cache-id', u32(0)), ('l3-cache-id', u32(0)),
            ('state', cstr('running' if i == 0 else 'stopped')),
            ('timebase-frequency', u32(timebase)), ('peripheral-frequency', u32(timebase)),
            ('fixed-frequency', u32(timebase)),
            ('plj110-cluster', u32(plj110_cluster[i])), ('plj110-core', cstr(plj110_core[plj110_cluster[i]])),
        ]))
    cpus = node('cpus', [ph(), ('#address-cells', u32(1)), ('#size-cells', u32(0))], cpu_nodes)
    gic = node('gic', [ph(), ('compatible', cstr('arm,gic-v3')),
        ('interrupt-controller', b''), ('virtual-timer-intid', u32(27)),
        ('reg', u64(GICD - SOC_BASE, GICD_SIZE, GICR - SOC_BASE, GICR_SIZE))])
    # This option only changes disp0, never the D93 product or artwork subtype.
    if d93 and not d93_native:
        canvas_w, canvas_h = D93_CANVAS
    elif fill:
        canvas_w, canvas_h = CANVAS_W, CANVAS_H
    else:
        canvas_w, canvas_h = D22_CANVAS_W, D22_CANVAS_H
    io = node('arm-io', [ph(), ('device_type', cstr('plj110-io')),
        ('compatible', cstr('plj110-io') + cstr('arm-io')),
        ('#address-cells', u32(2)), ('#size-cells', u32(2)),
        ('ranges', u64(0, SOC_BASE, 0x40000000 - SOC_BASE))], [gic,
        node('wdt', [ph(), ('no-pmu', u32(1))]),
        node('disp0', [ph(), ('device_type', cstr('display-subsystem')),
            ('compatible', cstr('plj110,display')),
            ('canvas-width', u32(canvas_w)), ('canvas-height', u32(canvas_h))])] + ([
        # launchd loads wifid only if io_device_tree_entry_exists_with_name("wlan")
        # (com.apple.wifid.plist _LimitLoadToDeviceTree = [wlan, marconi-wifi]).
        # Shape of the iPhone X /arm-io/uart4/wlan node; MAC = the fake radio's.
        node('wlan', [ph(), ('device_type', cstr('wlan')),
            ('compatible', cstr('wlan-pcie,mt6653') + cstr('wlan-pcie')),
            ('module-instance', cstr('plj110')),
            ('local-mac-address', bytes([0x02, 0x58, 0x39, 0x57, 0x46, 0x01]))])] if wlan else []) + ([
        # 20H392 bluetoothd: IOServiceNameMatching("bluetooth") then a
        # recursive IODeviceTree search for local-mac-address (main
        # 0x100026af0: all-zero address -> errx(0, "No bluetooth on this
        # device."), log 327 exit status 0 every 10 s) and for the
        # transport-encoding/-speed CFData4B LE it reads (1 = H4). The board
        # worker owns the 24 Mbaud line. No compatible: no driver matches.
        # 24A446 sends its local address to BlueTool. Use the same board
        # identity as the firmware's FC1A, not the old iOS 16 placeholder.
        node('bluetooth', [ph(), ('device_type', cstr('bluetooth')),
            ('local-mac-address', d93_local_address() if d93 else bytes([0x02, 0x58, 0x39, 0x42, 0x54, 0x01])),
            ('transport-encoding', u32(1)), ('transport-speed', u32(24000000))])] if bluetooth else []) + ([
        # libMobileGestalt looks up IODeviceTree:/arm-io/aop/iop-aop-nub/als
        # (the D22 ALS sits behind AOP). Without it MG answers
        # ambient-light-sensor=false and CoreBrightness logs "ALS is not
        # supported on this device", ignoring PLJ110AmbientLight's lux (log
        # 328). Path only: no als-colorCfg (no color ALS claimed), no
        # compatible, no AOP MMIO.
        node('aop', [ph()], [node('iop-aop-nub', [ph()], [
            node('als', [ph(), ('device_type', cstr('als'))])])])] if als else []))
    if camera:
        # HakiOS's metadata-only ISP node: MobileGestalt reads camera-rear
        # here for still-camera/rear-facing-camera (Camera.app discovery).
        # Both physical sensors are present; only mode2 exposes the native
        # capture path. No compatible/device_type/reg: do not match an Apple
        # ISP driver or claim a working capture engine. READY remains gated
        # by the kernel's actual ID probes and the bridge's status checks.
        io.children.append(node('isp', [ph(), ('camera-rear', u32(1)),
            ('camera-front', u32(1))]))
    fb = node('plj110-fbcon', [ph(), ('reg', u64(FB, FB_SIZE)),
        ('width', u32(FB_W)), ('height', u32(FB_H)), ('stride', u32(FB_STRIDE))])
    product = node('product', [ph()] + product_properties(island=island, d93=d93))
    if d93:
        product.props.append(('builtin-mics', 0, u32(4)))
        if bluetooth:
            product.props.append(('bluetooth-le', 0, u32(1)))
            product.props.append(('bluetooth-lea2', 0, u32(1)))
        product.children.append(node('audio', [ph(), ('acoustic-id', u32(0x1f50)),
            ('stereo-sound-recording', u32(1)), ('supportedChannels', u32(0x0f)),
            ('enabledChannels', u32(0x0f))]))
    if haptic:
        # HakiOS D22 Actuator discovery. Physical READY is separately gated
        # by the native HAL; these are capabilities, not Apple GPIO/MMIO.
        haptic_props = [ph(), ('closed-loop', u32(1)), ('supports-3rd-party-haptics', u32(1))]
        if d93:
            haptic_props.append(('power-control-features', u32(2)))
        product.children.append(node('haptics', haptic_props))
    if torch or camera:
        # The node itself is video-camera discovery; flash is independent.
        # Neither describes an Apple ISP/MMIO/GPIO route or capture READY.
        camera_props = [ph()]
        if torch:
            camera_props.append(('flash', u32(1)))
            if d93:
                camera_props.append(('front-flash-capability', u32(1)))
        product.children.append(node('camera', camera_props))
    board, product_type, target = (D93_BOARD, D93_PRODUCT, D93_TARGET) if d93 else \
        (COMPATIBILITY_BOARD, COMPATIBILITY_PRODUCT, 'D22')
    root = node('device-tree', [ph(),
        ('compatible', cstr(board) + cstr(product_type) +
         cstr('mediatek,MT6993') + cstr('oppo,plj110') + cstr('xiaomi,plj110') + cstr('AppleARM')),
        ('model', cstr(product_type)), ('target-type', cstr(target)),
        ('target-sub-type', cstr(board)), ('manufacturer', cstr('OPPO')),
        ('plj110-hardware-model', cstr('OPPO Find X9')), ('plj110-hardware-board', cstr('PLJ110')),
        ('serial-number', serial_property()),
        ('#address-cells', u32(2)), ('#size-cells', u32(2))] + model_properties(),
        [chosen, node('defaults', [ph(), ('no-effaceable-storage', u32(1)),
            # Stock 24A446 d93ap value; without it XNU clips to CONFIG_VNODES=1024 and vnode-jetsams daemons.
            ('kern.maxvnodes', u32(14000))]),
         node('options', [ph()]),
         node('buttons', [ph(), ('home-button-type', u32(2))]), cpus, io, fb, product])
    if baseband:
        # Cellular discovery metadata from the original 20H392 D22AP tree.
        # MobileGestalt reads /baseband/class; the Coachz reference supplies
        # the same node but its J121AP/mav16/eUICC profile is not ours.
        # No Apple GPIO, SPMI, interrupt or MMIO descriptions: the PLJ110 bridge
        # publishes its own services, and the physical MD still boots via CCCI.
        root.children.append(node('baseband', [ph(), ('class', u32(3)),
            ('compatible', cstr('baseband,n41')), ('device_type', cstr('baseband'))]))
        product.props.append(('baseband-chipset', 0, cstr('mav24' if d93 else 'mav17')))
    return root


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('out', type=Path)
    ap.add_argument('--timebase', type=lambda s: int(s, 0), default=TIMEBASE)
    ap.add_argument('--console-base', type=lambda s: int(s, 0), default=0)
    ap.add_argument('--console-size', type=lambda s: int(s, 0), default=0)
    ap.add_argument('--ram-window', choices=RAM_WINDOWS, default='legacy512')
    ap.add_argument('--baseband', action='store_true', help='include D22AP cellular discovery metadata (no hardware driver)')
    ap.add_argument('--torch', action='store_true', help='advertise flash capability for plj110_torch=3 integration')
    ap.add_argument('--camera', action='store_true', help='native dual-camera discovery metadata (no Apple ISP driver)')
    ap.add_argument('--haptic', action='store_true', help='enable closed-loop/native Actuator discovery')
    ap.add_argument('--bluetooth', action='store_true', help='publish /arm-io/bluetooth for bluetoothd')
    ap.add_argument('--als', action='store_true', help='publish the D22 AOP ALS path for MobileGestalt')
    ap.add_argument('--island', action='store_true', help='opt-in 2556 artwork subtype for native iOS 16 SystemAperture')
    ap.add_argument('--dump', action='store_true')
    a = ap.parse_args()
    root = build(timebase=a.timebase, console_base=a.console_base, console_size=a.console_size, ram_window=a.ram_window,
                 baseband=a.baseband, torch=a.torch, haptic=a.haptic, bluetooth=a.bluetooth, als=a.als,
                 camera=a.camera, island=a.island)
    a.out.parent.mkdir(parents=True, exist_ok=True)
    blob = adt.serialize(root)
    a.out.write_bytes(blob)
    if a.dump:
        adt.dump(root)
    print(f'{a.out}: {len(blob)} bytes')


if __name__ == '__main__':
    main()
