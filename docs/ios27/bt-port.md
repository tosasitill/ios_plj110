# iOS 27 (24A446) Bluetooth port: state, design and file requests

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

Branch fix/ios27-bt-port, kernel patch 0050. Host-only; no device operation, no build, no image. The 20H392 binding inventory is in [bt-port-inventory.md](bt-port-inventory.md).

Status note (2026-12-15): this is the offline record from the r51-r53 era. Patch 0050 still lives in plj110/xnu/ios27/ but is not in the patch table of plj110/build/plj110-boot.sh; the current Bluetooth status is in [plj110/bluetooth/README.md](../../plj110/bluetooth/README.md).

## 1. Observations (existing logs only)

- ~/ios27-d93-r51-usb.txt, r52, r53 (Mac): kernel session completes ("PLJ110 BT: complete firmware session chip=6653 baud=24000000 driver-own verified", 2.211 s in r51). Stock bluetoothd (pid 95, ppid 1) is exec'd at about 4.0 s and stock BlueTool (pid 197) at 7.2 s. Nothing in the logs shows an H4 transport, PLJ110BluetoothLaunch, PLJ110H4Transport or any PLJ110BlueTool; "PLJ110 Sandbox: bluetoothd privilege 12000 granted (skywalk entitlement)" and "privilege 1002 denied" are the only BT-specific daemon lines. r53 log ends at 4.3 s (short capture), so r51/r52 are the references.
- All user-space installers fail on the SystemOS union: "PLJ110 CBN/TORCH/CAMERA/MIC HAL/HAPTIC HAL/SPEAKER HAL/UI ... errno=30" at 0.919-0.921 s (r51). plj110_bt_root was not set in these candidates, so there is no "PLJ110 BT ROOT" line; the same EROFS would apply.
- Inference: bluetoothd on 24A446 starts without any PLJ110 transport, so it cannot reach the chip; the missing piece is installation plus the arm64e bridge, not the firmware session.

## 2. Payload inventory (20H392, from source; details in the inventory file)

Root payload (package.py): six binaries (btctl, PLJ110H4Transport.dylib, PLJ110BluetoothLaunch, PLJ110BlueTool, PLJ110SettingsBTDiag.dylib, PLJ110BTAudioDiag.dylib), two replaced job plists (com.apple.bluetoothd, com.apple.BlueTool, Program-only overrides), the launchd cache /System/Library/xpc/launchd.plist (append-only, commit file, last), optional PreferencesUI Settings.plist with the Bluetooth capability gate removed. Kernel-side: plj110_bt_settings_exec_env.inc (Preferences) and plj110_bt_audio_exec_env.inc (coreaudiod) add DYLD_INSERT_LIBRARIES; there is no kernel injector for bluetoothd (PLJ110BluetoothLaunch sets BT_HCI_TRANSPORT, PLJ110_BT_VENDOR, DYLD_INSERT_LIBRARIES then execs it). Fixed-address bindings: 3 in PLJ110H4Transport, 31 text edits + 32 guard sites in PLJ110Vendor16, 11 in PLJ110Capabilities16 (42 of 44 table slots), 14 in the Settings diagnostic (8 native + 6 ObjC), 4 GOT rebinds in the audio diagnostic. All are 20H392 arm64 VAs/instruction words, every pointer is raw (no PAC), the build target is arm64-apple-ios16.0.

## 3. What this branch changes

### 3.1 Kernel: plj110/xnu/ios27/0050-bt-before-systemos.patch

- bsd/kern/kern_exec.c: on the APFS root with plj110_bt_root != 0, call plj110_bluetooth_root() before plj110_mount_systemos() (same place and rule as 0044's Metal install; Metal block unchanged). The old post-union call becomes plj110_bluetooth_root_view() when the early call ran, otherwise it is the unchanged plj110_bluetooth_root() (iOS 16 line untouched).
- bsd/kern/plj110_bluetooth_root.inc: new read-only plj110_btr_verify_view() and plj110_bluetooth_root_view(); it classifies every embedded file in the final union view and logs "PLJ110 BT ROOT: SystemOS view N/M files match errno=E". Nothing is written after the union mount.
- Log receipts: "PLJ110 BT ROOT: before SystemOS install result errno=%d", the existing per-file "install <path> errno=" lines, then the view line.
- The embedded installer itself (hash-verified originals, .plj110-orig hard-link backups, temp, rename, restore mode plj110_bt_root=2) is unchanged and is the same code that ran on 20H392.

### 3.2 Host tool: plj110/bluetooth/root_header.py

Accepts ios_build 24A446 in addition to 20H392. For 24A446 the commit (last) file is named in the payload manifest as commit_file instead of being the launchd cache. Test: plj110/bluetooth/test_root_header_build.py.

## 4. Host verification (labels: host verification only)

- Patch series: scratch overlay of plj110-overlay.list files with 0004, the r39 list, 0044..0049 applied in order (script /tmp/mkovlbt.sh) all apply; 0050 overlay hunks pass git apply --check there. The kern_exec.c hunks pass git apply --check against a byte-identical copy of the r53 work tree file plj110/out/ios27-xnu-ram-r1/plj110-a623f7551ea5/work/bsd/kern/kern_exec.c (cmp exit 0).
- Compile check: clang -fsyntax-only with the recorded kern_exec.o.json command of that r53 plj110 build (arm64e, ARM64_BOARD_CONFIG_PLJ110, ios 27 SDK flags), on the patched kern_exec.c and patched plj110_bluetooth_root.inc with a stub generated plj110_bt_root.inc forcing PLJ110_BT_ROOT_PRESENT=1: exit 0 for the baseline and the patched copy; a deliberate misspelling inside plj110_btr_verify_view is rejected, so the new code is really compiled. This is a syntax/type check, not a link or a boot.
- python3 -I plj110/bluetooth/test_root_header_build.py: 3 tests OK; test_settings_header.py still OK.

## 5. NOT done (needs 24A446 binaries that are not on the Mac)

The Mac holds no 24A446 userland binary (only kernelcache, firmware and device-pull fragments such as the r47 DSC page cache and launchd/usermanagerd). Per the coordinator, nothing is downloaded; so none of the following was derived and none may be claimed:

- bluetoothd 24A446 arm64e: transport selection (BT_HCI_TRANSPORT consumer), POSIX H4 ops slots, teardown thunk, every PLJ110Vendor16/PLJ110Capabilities16 hook word (the 20H392 values are 20H392-only), and whether the stock iOS 27 HCI/vendor layer still has the same init sequencer.
- BlueTool 24A446: com.apple.BlueTool XPC contract (PLJ110BlueTool.c is a 20H392 contract) and whether bluetoothd still talks to it.
- launchd on 24A446: whether /System/Library/xpc/launchd.plist still exists and is authoritative, job plist names; an alternative that avoids it is a kernel exec-env injector for bluetoothd plus plj110execswap for BlueTool (exec swap exists, one entry only).
- MobileGestalt: whether key bluetooth is still answered by cache/compute in the DSC libMobileGestalt, the iOS 27 CoreBluetooth gate, BluetoothManager _attach; the 20H392 Settings.plist gate may live elsewhere or be gone.
- AMFI/dyld policy for DYLD_INSERT_LIBRARIES into a platform binary under the plj110 AMFI policy and the ad-hoc signing of an arm64e dylib (not exercised on iOS 27 by any PLJ110 injector yet; UI bridge is blocked by errno=30 in r51). Pointer authentication of every function pointer/trampoline in PLJ110H4Transport/PLJ110Vendor16 (raw LDR x16/BR x16, unsigned vtable slot stores) must be redesigned, the sources and build.py are arm64 only.
- Rebuilding payloads for arm64e and generating a 24A446 root-payload.json/plj110_bt_root.inc.

## 6. Exact files needed from the phone (read-only, targeted, by the coordinator)

System volume Rave24A446.D93OS (lower root):
- /usr/sbin/bluetoothd
- /usr/sbin/BlueTool
- /System/Library/LaunchDaemons/com.apple.bluetoothd.plist
- /System/Library/LaunchDaemons/com.apple.BlueTool.plist
- /System/Library/xpc/launchd.plist (existence and size first; pull only if present)
- /usr/sbin/coreaudiod and a listing of /System/Library/Audio/Plug-Ins/HAL/ (BTAudio plug-in name) only if the audio diagnostic is wanted
- /Applications/Preferences.app/Preferences (only for the Settings diagnostic)

SystemOS cryptex, dyld shared cache (use plj110/out/ios27-r47-offline/dsc.py with dscmap.json; sizes below are start-to-next-image in that map, so only approximate):
- /System/Library/Frameworks/CoreBluetooth.framework/CoreBluetooth at 0x20707f000 (+0x10d000)
- /System/Library/PrivateFrameworks/MobileBluetooth.framework/MobileBluetooth at 0x202d52000 (+0x3a000)
- /System/Library/PrivateFrameworks/BluetoothManager.framework/BluetoothManager at 0x256297000 (+0x14000)
- /usr/lib/libMobileGestalt.dylib at 0x1af9ea000 (+0x97000)
- /System/Library/PreferenceBundles/BluetoothSettings.bundle/BluetoothSettings at 0x24edd7000 (+0x2e000)
- the DSC UUID and its local symbols file if present beside the cache

Order of value: bluetoothd, BlueTool, the two job plists, then the DSC images.

## 7. Next device round (not before the above is derived and built)

1. With 24A446 originals available: derive hooks, rebuild arm64e payload (candidate.py with a 24A446 branch), run root_header.py to embed it, build kernel = patch list + 0050.
2. Candidate boot args: plj110_bt=1 plj110_bt_init=1 plj110_bt_fc=1 plj110_bt_root=1 (rollback image: plj110_bt_root=2). Expected receipts, in order: "PLJ110 BT ROOT: before SystemOS install result errno=0", per-file install lines, "SystemOS view N/N files match errno=0", then PLJ110 H4/bridge lines. Absence of the view line or N<M means the lower-root files are not visible through the union (design assumption of 0044, not yet observed for BT).
3. Observation order: PLJ110 BT ROOT lines, bluetoothd launch and bridge install lines, first HCI traffic, only then Settings/scan. Park in fastboot per project rule.
