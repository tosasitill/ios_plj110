# 20H392 (iOS 16.7.16, arm64) Bluetooth bridge: binding inventory

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

Scope: read-only static reading of worktree ios27-bt, plj110/bluetooth/ unless a full path is given (kernel files are under plj110/kernel/src/). VA means the preferred (unslid) Mach-O VA in stock /usr/sbin/bluetoothd 20H392 unless another image is named. Line numbers are file:line of the current sources. Only what the 20H392 code does is stated; nothing is claimed about iOS 27. UNKNOWN marks anything the sources do not settle.

Class legend (re-derivation method): SYM = symbol/export lookup; STR = string xref; INS = instruction pattern; LAY = vtable/struct layout; XPC = XPC message contract; JOB = launchd job/plist; N/A = not needed (own code or own kernel ABI). A "?" means the source does not say how the value was found; the class is the method the validation implies.

## 1. Summary: hook points per source file

| File | Stock image(s) touched | Hook points | Detail |
|---|---|---|---|
| PLJ110H4Transport.c | bluetoothd | 3 install points (2 __DATA slot swaps, 1 text BL patch) | 7 instruction-contract groups + 3 slot-equality checks + UUID |
| PLJ110Vendor16.c | bluetoothd | 31 fixed text edits (+11 from PLJ110Capabilities16 = 42 of capacity 44) | 21 function redirects (14 with trampoline-to-original, 1 bridge), 10 in-place word patches; 32 read-only guard sites, 1 config blob, 3 descriptors |
| PLJ110Capabilities16.c | bluetoothd | 11 hook-table entries (consumed by Vendor16) | plus 9 native setter calls, 9 native cache-getter/byte pairs, 2 model getters, 1 submit, 1 advance, 1 fail call |
| PLJ110Bootstrap16.c/.h | none (own kernel ABI) | 0 | IOKit class PLJ110BluetoothTransport + 4 sysctls |
| PLJ110XPC16.h | none (declarations only) | 0 | libxpc imports verified against stock BlueTool offline |
| PLJ110BlueTool.c | replaces BlueTool job Program; stands in for /usr/sbin/BlueTool | 1 XPC service contract | com.apple.BlueTool, 3 message strings |
| PLJ110BluetoothLaunch.c | replaces bluetoothd job Program; execs stock bluetoothd | 0 patches, 3 env vars | stock fallback unsets them |
| PLJ110SettingsBTDiag.c | Preferences, MobileBluetooth, BluetoothManager, libMobileGestalt, CoreBluetooth, image holding BTSDevicesController (name UNKNOWN) | 14 (8 native text hooks + 6 ObjC method swizzles) | opt-in, observe-only |
| PLJ110BTAudioDiag.c | BTAudioHALPlugin driver (in coreaudiod), bluetoothd | 4 lazy/GOT pointer rebinds | opt-in, observe-only |
| btctl.c | none | 0 | status client for PLJ110BluetoothTransport |
| launch_cache.py | /System/Library/xpc/launchd.plist | 2 Program overrides (6 appended objects) | exact size/geometry pinned |
| package.py | all payload targets | 10 payload files | see section 4 |
| settings_boot.py / candidate.py / build.py | none (boot args, build orchestration) | 0 | see sections 3.10, 5 |
| test_h4_teardown_guard.py / test_mg_cache.py | none | 0 | host tests that pin constants |

## 2. Image pins (UUID / hash)

| Image | UUID / hash | Where pinned (file:line) |
|---|---|---|
| bluetoothd (20H392 arm64, cputype ARM64, subtype 0) | AA9424E8-0648-34E2-B3CF-E6C793B9D471; SHA256 8b7c0a0bea51544db82269d7f2775ab7996b8740927283428c4753e032df3a8f | PLJ110H4Transport.c:35-37,201-218; PLJ110BTAudioDiag.c:69,72; package.py:19-20,86-87; build.py:148-149 |
| Preferences (main executable) | B2ED1830-FB2B-3702-B254-17872B2E0A97 | PLJ110SettingsBTDiag.c:22,28,427; package.py:95; build.py:133 |
| BluetoothManager.framework | 54FB08F7-FE66-344D-B7CE-31838CDEE572 | PLJ110SettingsBTDiag.c:23,29,270,432; package.py:96 |
| MobileBluetooth.framework | FDE5B98E-2257-35C8-B323-92B824492207 | PLJ110SettingsBTDiag.c:24,30,430; package.py:97 |
| libMobileGestalt.dylib | CD8ECDF2-C5B8-3246-9B8A-D30D6FAF2752 | PLJ110SettingsBTDiag.c:25,34,434 (not in build.json contract) |
| CoreBluetooth | 40850243-24A8-3402-9B19-3392D4AF072B | PLJ110SettingsBTDiag.c:33,268 (only the add-image callback; not in build.json contract) |
| Image defining BTSDevicesController | 433BD22D-8355-342F-BA34-D2471DC01CB0; image name UNKNOWN (not named in source) | PLJ110SettingsBTDiag.c:32,266 (not in build.json contract) |
| BTAudioHALPlugin.driver (hosted in coreaudiod) | 9899D1C1-2F49-3AAB-9223-DFAD564CFE2E | PLJ110BTAudioDiag.c:68,70; package.py:104; build.py:141 |
| coreaudiod / BlueTool | no UUID pinned (coreaudiod by getprogname only, PLJ110BTAudioDiag.c:481; BlueTool replaced, not patched) | |
| PreferencesUI Settings.plist | SHA256 eaa1d667...0957 (full: eaa1d66b12febdb8f03aec21ae0724916830e499c14657d3da712039280d0957) | package.py:24,55 |
| /System/Library/xpc/launchd.plist | size 796447, 22269 objects, table offset 707339, version 7, 533 LaunchDaemons | launch_cache.py:16-21,42-50 |

## 3. Per-file inventory

### 3.1 PLJ110H4Transport.c (injected into stock bluetoothd via DYLD_INSERT_LIBRARIES)

Stock Mach-O: bluetoothd, UUID AA9424E8. Constructor install() (189-251): finds the MH_EXECUTE image (194-198), checks cputype ARM64 / subtype 0 / sizeofcmds (201), LC_UUID (206-218), then slot checks (220-224), close contract (228-242), teardown guard (243), vendor install (247), and only then swaps the two slots (248-249).

| Item (VA / value) | C identifier | Line | Purpose | Validation | Class |
|---|---|---|---|---|---|
| 0x100844168 (open slot), 0x100844178 (close slot), 0x100844180 (write slot, compare only) | OPEN_SLOT, CLOSE_SLOT, literal | 25-26,220-222,248-249 | resolved ops table of the stock POSIX (UART.SK/Skywalk) transport; open and close pointers replaced with serial_open/serial_close | each slot must equal slide+NATIVE_* before any change | LAY |
| 0x100066bdc, 0x1000674d0, 0x100067610 | NATIVE_OPEN, NATIVE_CLOSE, NATIVE_WRITE | 27-29,63,220-222 | stock POSIX open/close/write bodies; close is called after the cancel ioctl | slot equality; close prologue words (231) | INS |
| 0x1008441c8 | u32 fd global | 48,72,92,102,108 | native transport fd (int32, -1 = closed); set to cu.bluetooth fd | none (raw access) | LAY |
| 0x1008441cc, 0x1008441d0 | kqueue fd globals | 93 | set to UINT32_MAX: no Skywalk kqueues | none | LAY |
| 0x1008494e0 | pointer global | 72 | non-zero means native transport already open | none | LAY |
| 0x1008494e8, 0x1008494ec | RX stop / exited u32 | 54-55,58,94 | stop flag set before cancel ioctl; exited flag cleared on open (native RX 100067af0..b18 consumes them) | close_contract rows 233-234 | INS |
| 0x1000e6948 called as (0x1008484e0, 4096, 0x4c0) | buffer_fn | 98-99 | init H4 buffer object before RxLoop starts (tail recovered at 0x1000671cc..228, comment 95) | none at runtime | INS |
| 0x10009bc1c(0x1008494f0), 0x10009bc40(0x1008494f0) | cond_fn | 100-101,109 | native condition init / destroy | none | INS |
| 0x10009ba90(0x100849520, 0x100067908, NULL) | thread_fn | 104-106 | native thread create for RxLoop (entry 0x100067908); bit0 = success | none | INS |
| 0x1000674d0 {d10183ff,a9025ff8,a90357f6,a9044ff4}; 0x1000674f8 {d0003f08,52800029,b904e909}; 0x100067af0 {b944eae8,34000148,940084ea,d0003f08}; 0x100067b00 {52800029,b904ed09,d0003f00,9113c000} | close_contract | 228-235 | prove the stop-flag/exit handshake the cancel path relies on (rows contain ADRP/BL, so they bind to this exact image) | memcmp, abort install on mismatch | INS |
| 0x1000f3b44 {a9bf7bfd,910003fd,97ffcbd8,94027bea}; 0x1000e6aac {d0003ae8,f9442908,b9400109,34000069,f9403100,d61f0000} | contract (teardown fn, transport thunk) | 146-152 | prove thunk loads table from 0x100844850, checks type word, tail-jumps to table+0x60 | memcmp, abort guard on mismatch | INS |
| 0x1000f3b4c (the BL inside teardown fn; stock word 0x97ffcbd8 targets the thunk) | call, word | 162-169,178-179 | only text patch: BL redirected to naked teardown_guard (null +0x60 slot returns instead of jumping to 0) | BL range +-128 MiB check (164); vm_protect COW R/W then R/X (170-185) | INS |
| 0x100844850 (pointer to current transport table), 0x1000e6aac | td_table_global, td_thunk | 126-127,160-161 | data for the naked guard; table type word at +0, slot at +0x60 | covered by thunk contract | LAY |
| 0x100844228 (H4 table), +0x20 = 0x1000685c0, other thunk caller 0x1003ca25c | comment only | 115-125 | documentation of why guard is call-site local; 0x1003ca25c is deliberately untouched | test_h4_teardown_guard.py:68 | LAY |
| 0x4b1, 0x4b5, 0x65 | return codes | 61,71,72,82,91,102,110 | stock-compatible status returned from open/close failures; origin of the values not documented | none | INS ? |
| _IO('X',1) = 0x20005801 | PLJ110_SERIAL_CANCEL_READ | 42-43,56 | private kernel ioctl, own ABI | _Static_assert | N/A |
| /dev/cu.bluetooth, TIOCEXCL, raw termios | serial_open | 81-91 | own kernel device | errno checks | N/A |

Environment contract: BT_HCI_TRANSPORT=H4:POSIX is consumed by stock bluetoothd (not by this file); the parse site in bluetoothd is UNKNOWN. README:359-361 says it selects the H4 table at 0x100844228.
Arm64-specific assumptions: see section 7.

### 3.2 PLJ110Vendor16.c (type-zero vendor routing; linked into PLJ110H4Transport.dylib)

Stock Mach-O: bluetoothd. Entry: plj110_vendor16_install (402-605), reached only if env PLJ110_BT_VENDOR=MT6653 (406-407) and kern.plj110_bt_boot == 0 (409-412), then host_flow_contract() (414). Edits are applied by jump_words (289-295: LDR x16,#8; BR x16; .quad target) after every site's 'before' words are compared (497-503). Trampolines (original 4 prologue words + jump to native+16) live in the dylib's own __TEXT,__plj110tramp page (305-314, 511-544).

Fixed edit table (struct edit, array edits[44], 415-483). Index = position in table; "tramp" = original reachable through trampoline.

| # | VA | Line | Before -> after (words) | Replacement | Purpose | Class |
|---|---|---|---|---|---|---|
| 0 | 0x1002590e4 | 419 | aa0103f4 -> aa1f03f4 | in-place | base ctor: chip type (obj+0x260) = enum 0 (THIRD_PARTY_DONGLE) instead of arg | INS |
| 1 | 0x10025994c | 420 | aa0103f4 -> aa1f03f4 | in-place | derived ctor: same | INS |
| 2 | 0x100166c74 | 423 | 51000409,713e793f -> 2a0003e9,713e7d3f | in-place | accept 0..3999 instead of 1..3999 (range check on the chip/type argument; owning function not named in source) | INS |
| 3 | 0x100166a04 | 424 | 4-word prologue | vendor_init (tramp=original_init) | type 0: zero VSC ops/bridge, keep generic callback | INS |
| 4 | 0x100166e48 | 425 | 4-word prologue | register_callbacks (tramp) | type 0: store callback at 0x1008507b8 | INS |
| 5 | 0x10010bd34 | 427 | d0002f01,91271c21,52800000,17fff5db | plj110_cap16_supported | record real SupportedCommands completion, then native advance | INS |
| 6 | 0x10010c03c | 433 | 34000260,aa0003f3 -> aa0003f4,34000240 | in-place | LE features cb: save status in x20 before CBZ | INS |
| 7 | 0x10010c054 | 434 | f90003f3 -> f90003f4 | in-place | same callback: log/restore x20 status | INS |
| 8 | 0x10010c114 | 437 | b0002f01,912f0021,52800000,97fff4e3 | bridge at tramp+192 (MOV x0,x20; BLR publish; BR 0x10010c124) | LE features tail: call plj110_cap16_publish with real status | INS |
| 9 | 0x10010c01c | 438 | 4-word prologue | plj110_cap16_le_entry (tramp) | capture LE features 8 B | INS |
| 10 | 0x10010bde8 | 439 | 4-word prologue | plj110_cap16_local_entry (tramp) | capture local features 8 B | INS |
| 11 | 0x10010bbd8 | 440 | 4-word prologue | reset_complete (tramp) | HCI Reset completion: new capability epoch | INS |
| 12 | 0x10010bbe8 | 443 | 340002c0,aa0003f3 -> aa0003f3,340002a0 | in-place | reset cb: save status on both paths | INS |
| 13 | 0x10010bc48 | 444 | 52800000 -> 2a1303e0 | in-place | MOV w0,0 -> MOV w0,w19 (keep real status) | INS |
| 14 | 0x10050a18c | 445 | 4-word prologue | start_advertising (tramp) | refresh broadcaster legacy mode at +0x88 | INS |
| 15 | 0x10010c328 | 449 | 52800000 -> d503201f | in-place | LE support cb: drop forced success | INS |
| 16 | 0x10010c450 | 450 | 52800000 -> d503201f | in-place | LE buffer cb: drop forced success | INS |
| 17 | 0x10010c458 | 454 | 350000c0,a9bf7bfd,910003fd,aa0103e0 | states_complete (success tramp: CBNZ -> NOP) | SupportedStates (8 B pointer); label 0x1006eddd5 | INS |
| 18 | 0x10010c480 | 455 | same shape | filter_complete (success tramp) | FilterAcceptList size scalar; label 0x1006ede1a | INS |
| 19 | 0x10010c5d8 | 456 | same shape | pa_list_complete (success tramp) | PeriodicAdv list size scalar; label 0x1006edee4 | INS |
| 20 | 0x10010c600 | 460 | b0002f01,913c9421,52800000,17fff3a8 | cis_complete | CIS host-feature completion; label 0x1006edf25 | INS |
| 21 | 0x10010c610 | 461 | b0002f01,913d1021,52800000,17fff3a4 | subrating_complete | label 0x1006edf44 | INS |
| 22 | 0x10010c620 | 462 | b0002f01,913e2c21,52800000,17fff3a0 | default_subrating_complete | label 0x1006edf8b | INS |
| 23 | 0x10010c6ac | 463 | a9be4ff4,a9017bfd,910043fd,710b341f | host_flow_complete | 0c31 completion arms host_flow_active; label 0x1006ee068 | INS |
| 24 | 0x10010b9ac | 475 | 11001009 -> 2a0003e9 | in-place | ADD w9,w0,#4 -> MOV w9,w0: HostBufferSize payload excludes ACL header | INS |
| 25 | 0x100109724 | 477 | a9bd57f6,a9014ff4,a9027bfd,910083fd | hci_init (tramp) | clone 12 B HCI config (byte7=1, byte8=0, byte9=1) | INS |
| 26 | 0x10010b92c | 478 | d10143ff,a90257f6,a9034ff4,a9047bfd | host_buffer (tramp) | require 0c31/0c33/0c35 in SupportedCommands | INS |
| 27 | 0x10011d4a4 | 479 | d100c3ff,a9014ff4,a9027bfd,910083fd | completed_packets (no original) | send 0c35 via ID 0x5f submit | INS |
| 28 | 0x10011d060 | 480 | d10183ff,a90167fa,a9025ff8,a90357f6 | acl_rx (tramp) | zero-length ACL still returns a credit | INS |
| 29 | 0x10011a220 | 481 | d102c3ff,a90857f6,a9094ff4,a90a7bfd | hci_error (tramp) | 0c35 transport/enqueue failure -> native fatal | INS |
| 30 | 0x10011857c | 482 | d10343ff,a9095ff8,a90a57f6,a90b4ff4 | packet_rx (tramp) | catch failing 0c35 Complete/Status events | INS |
| 31-41 | table in PLJ110Capabilities16.c:260-275 | 490-496 | see 3.3 | jump to getter | capability getters | INS |

Trampoline slots: init tramp+0, callbacks +32, le +64, local +96, reset +128, advertising +160, bridge +192, states +256, filter +288, pa_list +320, hci_init +352, host_buffer +384, acl_rx +416, hci_error +448, packet_rx +480 (517-531). Native epilogue address used by the bridge: 0x10010c124 (540).

Read-only guards, host_flow_contract (327-400): 32 sites (335-369), each compared word-for-word before ANY text write; addresses: 0x1000f35f0, 0x10010975c, 0x100109794, 0x10010987c, 0x1001c23bc, 0x10010b99c, 0x10010b9b0, 0x10011d084, 0x10011d0e0, 0x10011d1c4, 0x10011d3c4, 0x10011d464, 0x10011d4b4, 0x10011d4d8, 0x10011fa80, 0x10011faa0, 0x10011fad0, 0x10011ebdc, 0x100115d10, 0x100115e74, 0x100115eb0, 0x1001123c4, 0x100112454, 0x1001163b4, 0x1000690ec, 0x100119110, 0x1001198a8, 0x1001198c8, 0x10009038c, 0x100090504, 0x10009055c, 0x10014a4cc. Purpose: config lifetime, packet capacities/queue bypass, error metadata, status-to-fatal route. Class INS.

Other fixed data/calls (all unvalidated except where noted):

| VA | C identifier | Line | Purpose | Validation | Class |
|---|---|---|---|---|---|
| 0x100863b20 | u32 HCI-module-initialized flag | 65,118,388 | must be 0 at install; 1 means skip config clone | contract 388 | LAY |
| 0x1001c2344 (arg 0x2e) | get_fn | 68 | registry getter for HCI config id 0x2e | guard 0x1001c23bc | INS |
| 0x100863910 | pointer global | 238 | current HCI config pointer; compared with host_config | none | LAY |
| 0x10067684e (12 B) | default_config | 371-373,389 | stock default HCI config blob 00 04 10 0a 0a 2d 10 00 00 00 00 00 | memcmp | LAY |
| 0x100845198 + k*24 (k=0..2) | descriptors[3][8] | 376-380,394 | command descriptors ID 0x5d/0x5e/0x5f = 0c31/0c33/0c35 (op LE16 at +2, mask word at +4, format at +6) | memcmp first 8 B (pointers are chained fixups, not compared) | LAY |
| 0x10010ca98 | submit_fn(0x5f, NULL, handle, count) | 99,105 | native command submit by descriptor ID (also Capabilities16:236) | none | INS |
| 0x1000902c0 | credit_fatal -> reset_fn | 60 | native fatal path (abort_with_payload) | guards 0x10009038c..0x10009055c | INS |
| 0x100863918 (==2) | u32 | 119 | HCI state gate for zero-length ACL credit | none | LAY |
| 0x1001163a4 | lookup_fn(handle) | 120-127 | connection lookup; record byte [2] = type (0 BR, 4 LE) | guard 0x1001163b4 | LAY |
| 0x10084f958 / 0x10084f95e | struct host_credit (6 B: handle,count,blocked,reserved) | 50-51,128-131 | BR / LE completed-packet tally | _Static_assert size 6 | LAY |
| 0x10014a4cc | status_fn | 168-169 | map HCI status to native status | guard 0x10014a4cc | INS |
| 0x1001094ac | advance(status, label) | 184,209 | native init-sequencer advance/log; labels (C strings in __cstring): 0x1006edfed, 0x1006eddd5, 0x1006ede1a, 0x1006edee4, 0x1006edf25, 0x1006edf44, 0x1006edf8b, 0x1006ee068 | none | STR |
| 0x10084ff20 | u32 chip type object | 264,278 | 0 = third-party dongle (type zero) | none | LAY |
| 0x100850030 (0x750 B), 0x100850780, 0x100850788 (kept), 0x100850790 (0x28 B), 0x10084f930, 0x10084f950, 0x1008507b8 | vendor_init, register_callbacks | 264-282 | VSC op table, vendor event hook, callback bridge, init/sleep parsers, generic callback slot | none (sizes from comment 5-8) | LAY |
| H4 packet: type byte 4 (event), total==6, p[0]=0x0e/0x0f, p[1]=4, opcode LE16 at p[3..4] or p[4..5], status p[5] or p[2]; metadata+4 = opcode LE16; H4-object+0xa data (comment 152) | packet_rx, hci_error | 149-176,135-147 | detect failing 0c35 | standard HCI + native ABI | LAY |
| kern.plj110_bt_boot | sysctlbyname | 409 | board must be ready | return 0 | N/A |
| PLJ110_BT_VENDOR | getenv | 406 | opt-in gate | strcmp MT6653 | N/A |
| constants 0x67, 0x274, 0x26d, 0xe11 | status values | 98,189,240 (0x67); 88 (0x274); 57 (0x26d, comment); 7-8 (0xe11, comment) | native status codes (invalid parameters, unsupported descriptor, enqueue/transport error relabel, NOT_IMPLEMENTED) | none | INS ? |

### 3.3 PLJ110Capabilities16.c / PLJ110Capabilities16.h (capability publisher; hooks installed by PLJ110Vendor16.c)

Stock Mach-O: bluetoothd. No UUID check of its own (runs only after PLJ110H4Transport's UUID check). Hook table plj110_cap16_hooks[] (260-275, count at 276, struct in .h:6-10); each entry is {VA, 4 'before' words, replacement}, installed as edits 31-41 by Vendor16 (490-496) with the same compare-then-jump scheme.

| VA | Entry | Line | Before words | Purpose | Class |
|---|---|---|---|---|---|
| 0x10025a114 | get_ext_adv | 261 | b9426008,51004d08,7100151f,1a9f27e0 | model getter: ext advertising (LDR w8,[x0,#0x260]; SUB; CMP; CSET) | INS |
| 0x10025a128 / 13c / 150 / 164 | get_periodic_adv / periodic_sync / past_sender / past_recipient | 262-265 | b9426008,51005908,711ee91f,1a9f27e0 | same shape, other chip-type windows | INS |
| 0x10025a4e8 / 4fc / 510 | get_ext_scan / enhanced_connection / spec_adv | 266-268 | b9426008,51004d08,7100151f,1a9f27e0 | same | INS |
| 0x10025a4d4 | get_coded_phy | 269 | b9426008,51005108,711ef11f,1a9f27e0 | same | INS |
| 0x1000f9d38 | get_phy_2m | 273 | d0003b48,39639508,12000100,d65f03c0 | local-2M predicate (lower-stack HCI getter); consumers 18e6e0 / 187d34 (short addresses in comment 271) | INS |
| 0x10026ec24 | get_adv_sets | 274 | a9be4ff4,a9017bfd,910043fd,b9426014 | advertising-set count getter | INS |

Other fixed values:

| VA | Use | Line | Purpose | Validation | Class |
|---|---|---|---|---|---|
| 0x1008448e0 + id*24 (id < 0xfd; op LE16 at +2; mask word at +4: high byte = bitmap byte index (<=0x2e), low byte = mask) | supports() | 47-55 | find HCI opcode in native descriptor table | none (bounds in code) | LAY |
| 0x100863938 | supported-commands bitmap | 47,54 | real SupportedCommands bytes | none | LAY |
| 0x1001094ac, labels 0x1006edbc0 (68) and 0x1006ed9c7 (151) | advance_fn | 66-69,151 | native init-sequencer advance/log | none | STR |
| 0x10029a838 (provider getter), 0x10029aba8 (model getter); model[0xa0] | publish_flags | 84-86 | provider object and model; byte 0xa0 = ext_adv | none | LAY |
| getter/byte pairs: 0x1002ddd70/0x10085cba8 (ext scan), 0x1002de06c/0x10085cbb8 (ext adv), 0x1002de368/0x10085cbc8 (periodic adv), 0x1002de5f8/0x10085cbd8 (periodic sync), 0x1002de888/0x10085cbe8 (PAST sender), 0x1002deb18/0x10085cbf8 (PAST recipient), 0x1002e0a1c/0x10085ccc8 (coded PHY), 0x1002e1228/0x10085ccf8 (spec adv), 0x1002e1524/0x10085cd08 (enhanced connection) | cache() | 76-80,87-95 | run the provider's original dispatch_once getter, then overwrite its cached byte | none | LAY |
| setters: 0x10017763c (spec adv), 0x100177630 (ext adv), 0x100177658 (adv sets), 0x10019a7e8 (ext scan gate -> byte 0x85a646), 0x10019a83c (Apple VSC scan gate, forced 0, byte 0x85a645), 0x100188390 (enhanced conn), 0x100192aec (coded PHY), 0x100178bbc (periodic adv), 0x10008efec (periodic sync) | set() | 81,106-114 | native standard-vs-vendor selector setters; comment 96-104 documents initCoreStack 1003c7110..7198 | none | INS |
| 0x10010ca98(0xd1, cb) | submit_fn | 232-236 | HCI 203b via descriptor ID 0xd1; byte 0x10086391c set to 1 around submit (purpose of that flag not documented) | none | INS |
| 0x1001c2284(*(void**)0x10084f598, error) | fail_fn | 240 | native init-failure sink | none | INS |
| broadcaster+0x88 (u32) | plj110_cap16_prepare_advertising | 251-257 | legacy mode word cached by constructor 100509670..6c4, read by 10050a230..254 | none | LAY |
| Opcodes 0x2035-0x203d, 0x2041/42, 0x203e-40, 0x2044-46, 0x205a/5b, 0x2059/5c/5d, 0x2043, 0x2030, 0x2032 ; local feature bit 38; LE feature bits 8,11,12,13,24,25; max sets 0xf0; software cap 5 (native memset_chk bound 35 = 7*5) | plj110_cap16_publish | 190-242,181,184-186 | standard HCI facts, native allocation limit | standard spec / native | N/A / INS |

### 3.4 PLJ110Bootstrap16.c / .h (own kernel interface; no stock binary)

| Item | Line | Purpose | Class |
|---|---|---|---|
| IOKit class PLJ110BluetoothTransport, IOServiceOpen type 0, selector PLJ110_BT_GET_STATUS, struct plj110_bt_status, PLJ110_BT_ABI_VERSION=1 (from ../kernel/src/bsd/dev/plj110_bluetooth.h) | 3,42-57 | read board status | N/A |
| READY gate: state==PLJ110_BT_READY, error 0, firmware_ready 1, chip_id 0x6653, baud 24000000, then kern.plj110_bt_boot==0 | 90-98 | board readiness | N/A |
| sysctls kern.plj110_bt_power (R 29, W 118), kern.plj110_bt_boot (37), kern.plj110_bt_note (W 19); os_log subsystem default, prefix PLJ110BT | 19-22,29,37,118 | ownership resume/sleep and logging | N/A |

### 3.5 PLJ110XPC16.h and PLJ110BlueTool.c (replacement for /usr/sbin/BlueTool -R)

Stock Mach-O: BlueTool (replaced as the job Program, not patched; no UUID). PLJ110XPC16.h:3-4 states every declared libxpc symbol is imported by the original 20H392 BlueTool (checked offline, not at runtime). Original client code sits in bluetoothd: constructs kMsgId/kMsgArgs at 0x1001d5804, sends RunBuiltinScript at 0x10027227c..290, reads result/firmware/manufacturer at 0x100272574..630 (comment PLJ110BlueTool.c:1-3).

| Item | Line | Purpose | Validation | Class |
|---|---|---|---|---|
| argv == ["-R"], geteuid()==501 | 55 | mimic stock job identity (user mobile, ProgramArguments [BlueTool, -R]) | return 2 otherwise | JOB |
| Mach service com.apple.BlueTool, listener flag 1u<<0 | 58-59 (PLJ110XPC16.h:16) | serve the stock service | none | JOB |
| request key kMsgId; value RunBuiltinScript (also RunCommand) | 19,22,42 | message selector | strcmp; unknown -> ENOTSUP | XPC |
| key kMsgArgs (dictionary), key script; values boot, init (-> plj110_bootstrap16_resume), deepsleep (-> plj110_bootstrap16_sleep) | 23-33 | the three observed script names | strcmp | XPC |
| reply keys result (int64: 0/1, native code semantic differs: 10/13 special), plj110_errno (own), output (string for RunCommand: "Unsupported controller command") | 40-43 | reply contract; firmware/manufacturer deliberately absent | none | XPC |
| dispatch queue org.plj110.bluetooth.bootstrap | 56 | own | | N/A |

### 3.6 PLJ110BluetoothLaunch.c (Program of job com.apple.bluetoothd)

Stock Mach-O: bluetoothd (exec'd unmodified; not patched here). Flow: euid 501 (26), plj110_bootstrap16_wait(60) then resume on EHOSTDOWN/success (27-28), access(/usr/lib/PLJ110H4Transport.dylib, R_OK) and access(/usr/sbin/bluetoothd, X_OK) (30), set env (34-36), execv /usr/sbin/bluetoothd (38-40). Any failure falls to stock(): unsetenv the three vars (16-18) and exec stock (19) so the stock job's Mach services stay served (comment 1-5).

| Item | Line | Purpose | Class |
|---|---|---|---|
| /usr/sbin/bluetoothd, args {path, NULL} | 14,38 | stock daemon path | JOB |
| BT_HCI_TRANSPORT=H4:POSIX | 34 | stock bluetoothd env selecting the POSIX H4 transport (consumer address UNKNOWN) | STR ? |
| PLJ110_BT_VENDOR=MT6653 | 35 | opt-in read by PLJ110Vendor16.c:406 | N/A |
| DYLD_INSERT_LIBRARIES=/usr/lib/PLJ110H4Transport.dylib | 36 | inject bridge after board ready | N/A |
| job identity (user mobile, uid 501), MachServices incl. com.apple.server.bluetooth | 26; package.py:34-35 | launchd contract | JOB |

### 3.7 PLJ110SettingsBTDiag.c (opt-in; injected into Preferences)

Gating: getprogname()=="Preferences" (515) and env PLJ110_BT_SETTINGS_DIAG=1 (516-517). install() (417-511): main executable UUID B2ED1830 (427), each framework dlopen'ed by absolute path and UUID-checked (278-298, 430-435): /System/Library/PrivateFrameworks/MobileBluetooth.framework/MobileBluetooth, /System/Library/PrivateFrameworks/BluetoothManager.framework/BluetoothManager, /usr/lib/libMobileGestalt.dylib. Shared-cache VAs are preferred Mach-O VAs; the address is slide+VA of that exact image (274-276, 453). Native hook validation per entry (451-463): dlsym(export) == slide+VA and dladdr base == image base (not for index 6, which has no export), then 4 'before' words. Install: trampoline (original 4 words + jump to native+16) in own __TEXT,__plj110tramp page (414-415, 464-480), COW patch of all pages (481-504).

| # | Hook (name) | Image | VA | Line | Before words | Class |
|---|---|---|---|---|---|---|
| 0 | BTAccessoryManagerAddCallbacks | MobileBluetooth | 0x1b0900a78 | 376-377 | d10283ff,a90567fa,a9065ff8,a90757f6 | SYM+INS |
| 1 | BTAccessoryManagerGetDefault | MobileBluetooth | 0x1b08fdee8 | 378-379 | d10343ff,a9095ff8,a90a57f6,a90b4ff4 | SYM+INS |
| 2 | BTLocalDeviceAddCallbacks | MobileBluetooth | 0x1b0918c30 | 380-381 | d10283ff,a90567fa,a9065ff8,a90757f6 | SYM+INS |
| 3 | BTLocalDeviceGetDefault | MobileBluetooth | 0x1b08fdad4 | 382-383 | d10383ff,a90967fa,a90a5ff8,a90b57f6 | SYM+INS |
| 4 | BTServiceAddCallbacks | MobileBluetooth | 0x1b08fde4c | 384-385 | a9bd57f6,a9014ff4,a9027bfd,910083fd | SYM+INS |
| 5 | BTSessionAttachWithQueue | MobileBluetooth | 0x1b08fd88c | 386-387 | d10183ff,a9025ff8,a90357f6,a9044ff4 | SYM+INS |
| 6 | __btSessionEventCallback (static, no export) | BluetoothManager | 0x1d4d0c380 (CALLBACK_VA, 26) | 388-389 | d10243ff,a9055ff8,a90657f6,a9074ff4 | INS (+STR/LAY ?) |
| 7 | MGGetBoolAnswer | libMobileGestalt | 0x19c55699c | 390-391 | d100c3ff,a9014ff4,a9027bfd,910083fd | SYM+INS |

Image selection: indices 0-5 MobileBluetooth, 6 BluetoothManager, 7 libMobileGestalt (394-399). Export names used for the dlsym check: 444-449 (index 7 maps to exports[6]).

Hook argument contracts: service_callbacks(void*,void*,void*) 300,306; default_fn(void*,void*) 301; attach_fn(4 x uintptr_t) 302,341; event_fn(void*,uint32,uint32,void*) 303,348; MG key test: CFStringGetLength==9 and CFStringGetCStringPtr(key, 0x08000100)=="bluetooth" (355-361), helpers via dlsym CFStringGetCStringPtr/CFStringGetLength (436-443).

ObjC swizzles (6), each validated by class lookup, selector type encoding and dladdr(IMP).dli_fbase == the UUID-matched image header:

| Class / selector | Image (by UUID callback) | Type encoding required | Line | Purpose | Class |
|---|---|---|---|---|---|
| CBXpcConnection -_handleInvalid, ivar _xpcConnection (type '@', not '@?') | CoreBluetooth | v16@0:8 | 101-122 | log which Mach service was invalidated; reads ivar via object_getIvar; xpc_connection_get_name via dlsym | STR + LAY |
| CBManager -xpcConnectionIsInvalid | CoreBluetooth | v16@0:8 | 145-159 | log | STR |
| CBManager -handleStateUpdatedMsg: | CoreBluetooth | v24@0:8@16 | 146,160 | log | STR |
| BluetoothManager -_attach | BluetoothManager (54FB..) | return type starts with 'B' | 177-189 | log entry/result | STR |
| BTSDevicesController -specifiers | image 433BD22D | @16@0:8 | 232-243 | log restricted/busy/toggling/initialized ivars (BOOL ivars "_bluetoothRestricted", "_bluetoothIsBusy", "_togglingPower", "_bluetoothInitialized", raw read at ivar offset, 192-198) | STR + LAY |
| BTSDevicesController -centralManagerDidUpdateState: | image 433BD22D | v24@0:8@16; manager -state must be q16@0:8 | 244-254,211-226 | log CBManager state and the four ivars | STR + LAY |

CoreBluetooth Mach service names recognised in logs (87-92): com.apple.bluetooth.xpc, com.apple.bluetoothuser.xpc, com.apple.server.bluetooth, com.apple.server.bluetooth.le.pipe.xpc, com.apple.server.bluetooth.classic.xpc, com.apple.server.bluetooth.le.att.xpc. Symbols via dlsym: xpc_get_type, xpc_connection_get_name, _xpc_type_connection (113-115).
Log sink: kern.plj110_bt_note sysctl + os_log "PLJ110 BT SETTINGS" (47-48), capped at 256 notes (39).
README-only facts (not used by code): CBXpcConnection initWithDelegate:queue:options:sessionType: at 0x1a5e33480 (+0xa4 queries MGGetBoolAnswer "bluetooth", CFString 0x1d80619c0); BluetoothManager _attach at 0x1d4d0ccf0 (CFString 0x1dac5d058) (README:55-67).

### 3.8 PLJ110BTAudioDiag.c (opt-in; injected into coreaudiod)

Gating: getprogname() is coreaudiod or bluetoothd (481) and env PLJ110_BT_AUDIO_DIAG=1 (482-483); then _dyld_register_func_for_add_image(on_image) (485). on_image (467-476): image UUID 9899D1C1 (BTAudioHALPlugin driver) or AA9424E8 (bluetoothd) (68-73,470-471). No instruction is changed; rebind_image (412-465) walks LC_SYMTAB/LC_DYSYMTAB/__LINKEDIT and the sections named __la_symbol_ptr and __got (430-431), matches indirect symbol names, saves the old pointer and writes the replacement (write_slot 401-410, vm_protect R/W then R).

| Rebound symbol | Replacement | Line | Purpose | Class |
|---|---|---|---|---|
| _xpc_dictionary_get_int64 | rep_get_int64 | 379 | record envelope after original returns | SYM |
| _xpc_dictionary_get_string | rep_get_string | 380 | same | SYM |
| _xpc_dictionary_get_value | rep_get_value | 381 | same | SYM |
| _xpc_dictionary_apply | rep_apply | 382 | same (block applier, 43,192,335) | SYM |

XPC message contract strings read from the envelope: kBTAudioMsgId (int64, 301), kBTAudioMsgDeviceUid (307), kBTAudioMsgMethod (311), kBTAudioMsgProcess (315). Mach service com.apple.BTAudioHALPlugin.xpc (comment 4-5; README:407, listed in the driver Info.plist AudioServerPlugIn_MachServices). Type identity is probed from created objects, no _xpc_type_* symbol (36,115-128). Limits: 16 dumps, 220 lines/dump, depth 3 (75-79, 205, 225). Class: SYM (imports) + XPC (envelope keys) + STR (service name).

### 3.9 btctl.c
Own client of PLJ110BluetoothTransport (19-26) using ../kernel/src/bsd/dev/plj110_bluetooth.h (PLJ110_BT_GET_STATUS, PLJ110_BT_GET_SECTION, ABI version). Touches no stock binary. Class N/A.

### 3.10 Python files

| File | Stock objects bound | Fixed values (file:line) | Validation | Class |
|---|---|---|---|---|
| launch_cache.py | /System/Library/xpc/launchd.plist | CACHE_PATH 13; limit 1 MiB 15; ORIGINAL_SIZE 796447, geometry {offset 4, ref 2, objects 22269, top 0, table 707339} 16-18; CANDIDATE_SIZE 798777 {objects 22275, top 22269, table 709645} 19-21; root keys {AppExtensions, LaunchDaemons, AppRemovalServices, SystemLibraryTreeState, Symlinks, VersionNumber} 22-23; VersionNumber 7 and 533 LaunchDaemons 46-50; key path '/System/Library/LaunchDaemons/<label>.plist' 64; uses private plistlib._BinaryPlistParser/_BinaryPlistWriter 44,75 | exact size/geometry, per-job Label/UserName mobile/ProgramArguments/no Program/MachServices contains service (63-70), exactly 6 appended objects (85-89), byte-prefix preservation (104-107) | JOB |
| package.py | bluetoothd UUID/SHA, 2 job plists, cache, Settings.plist | UUID 19, STOCK_SHA 20, SETTINGS_PATH 21, SETTINGS_SHA 24, BINARIES 25-32, JOBS 33-38, settings gate: item id 'Bluetooth' requiredCapabilities ['bluetooth'] 60-70 | build.json contract (85-111), per-job identity and Program-only diff (123-137), cache pair (142-147), Settings.plist hash and single-key delete (55-74) | JOB |
| build.py | none | jobs table 31-34; job identity 39-48; Program override 59; compile target arm64-apple-ios16.0 for all 6 binaries (91,96,106,112,119); bridge sources PLJ110H4Transport.c+PLJ110Vendor16.c+PLJ110Capabilities16.c+PLJ110Bootstrap16.c (96-103); adhoc codesign (94,104,110,116,124); build.json contract 128-164 (UUIDs 133-148, hook_count 8 and 4, transport_environment 163) | -Werror | N/A / JOB |
| settings_boot.py | none | BT_STOCK {plj110_bt:1, plj110_bt_init:1, plj110_bt_fc:1} 13; SCOPED_KEYS 14; COMPACT (plj110pl, plj110sl, plj110_wifi_power) 20; modes verify(root 0, diag 1, audio 1), install(1,1,1), rollback(2,0,0 + init/fc =0) 44-52 | duplicate/preset selector rejection 33-35, boot line length (39-40) | N/A |
| candidate.py | none (kernel + payload orchestration) | XNU_TAG xnu-8796.141.3 and XNU_COMMIT 28-29; JOB_NAMES 30; XNU patches 0001..0006 133-138; rollback replacements 79-85; selector validation 177-185; required plj110_bt/plj110_bt_init/plj110_bt_fc 196-198; retired plj110_bt_probe/raw/discovery 202; captured plj110_wifi_xo0..6 (record[:2]==19 00) 204-213; apple originals / settings original required with plj110_bt_root=1 187-190 | see lines | N/A |

### 3.11 Host tests that pin constants
- test_h4_teardown_guard.py:16-21 pins the teardown words, thunk words, CALL_VA 0x1000f3b4c, THUNK_VA 0x1000e6aac, TABLE_GLOBAL_VA 0x100844850; checks BL encode/decode and +-128 MiB range (24-59); asserts 0x1003ca25c appears once (68) and asm uses only x8/plj110 and no x30 (74-81).
- test_mg_cache.py compiles plj110_wipe_gestalt_cache from kern_exec.c and exercises epoch transitions over (plj110_ui, plj110_bt_init, plj110_als, plj110_camera, plj110_mgwipe) (33-35,109-128).

## 4. Root payload (package.py), 10 files

Source: package.py:25-38 (BINARIES, JOBS), 120-162 (assembly), 184-213 (manifest). All entries uid 0, gid 0 (174). The 10th file (Settings.plist) exists only when --settings-original is given (149-164); otherwise 9 files. install_order = entries order (200). Targets of new binaries must be absent; replaced files carry a sha256 precondition of the Apple original (175). Originals are saved under originals/ (176-183). Stock /usr/sbin/bluetoothd and /usr/sbin/BlueTool are never copied or modified (comment 118-119); the kernel PID1 installer (plj110_bt_root=1) only compares them to the supplied originals (README:233) and keeps replaced Apple files as <path>.plj110-orig hard links (README:236).

| # | Install path | Source (runtime/) | Mode | Precondition | What it replaces / how it binds to stock |
|---|---|---|---|---|---|
| 1 | /usr/bin/plj110-btctl | btctl | 0755 | absent | new status client |
| 2 | /usr/lib/PLJ110H4Transport.dylib | PLJ110H4Transport.dylib | 0755 | absent | new; DYLD-inserted into stock /usr/sbin/bluetoothd by PLJ110BluetoothLaunch |
| 3 | /usr/libexec/PLJ110BluetoothLaunch | PLJ110BluetoothLaunch | 0755 | absent | new; becomes Program of job com.apple.bluetoothd; execs stock bluetoothd |
| 4 | /usr/libexec/PLJ110BlueTool | PLJ110BlueTool | 0755 | absent | new; becomes Program of job com.apple.BlueTool; stock BlueTool -R is no longer run |
| 5 | /usr/lib/PLJ110SettingsBTDiag.dylib | PLJ110SettingsBTDiag.dylib | 0755 | absent | new; injected into Preferences by kernel exec-env (opt-in) |
| 6 | /usr/lib/PLJ110BTAudioDiag.dylib | PLJ110BTAudioDiag.dylib | 0755 | absent | new; injected into coreaudiod by kernel exec-env (opt-in) |
| 7 | /System/Library/LaunchDaemons/com.apple.bluetoothd.plist | launchd-candidates/ | 0644 | sha256 of original job | replaces stock job; identical keys except Program=/usr/libexec/PLJ110BluetoothLaunch (binary plist, build.py:59-61); ProgramArguments [/usr/sbin/bluetoothd], UserName mobile, MachServices com.apple.server.bluetooth kept |
| 8 | /System/Library/LaunchDaemons/com.apple.BlueTool.plist | launchd-candidates/ | 0644 | sha256 of original job | same, Program=/usr/libexec/PLJ110BlueTool; ProgramArguments [/usr/sbin/BlueTool, -R], MachServices com.apple.BlueTool kept |
| 9 | /System/Library/PrivateFrameworks/PreferencesUI.framework/Settings.plist | derived by settings_capability | 0644 | sha256 eaa1d66b...0957 | replaces stock; only the Bluetooth row (id 'Bluetooth') loses requiredCapabilities ['bluetooth'] (package.py:47-74; reason 50-53); re-serialised as binary plist (71) |
| 10 | /System/Library/xpc/launchd.plist | launchd-candidates/launchd.plist | 0644 | sha256 of original cache | replaces authoritative service cache with the append-only candidate (launch_cache.py); needed because launchd prefers the cache over the job plists (README:318) |

## 5. Boot args and kernel sysctls

Default board values in plj110/kernel/src/pexpert/arm/pe_serial.c:762-764: plj110_bt=1, plj110_bt_init=1, plj110_bt_fc=1. Read through plj110_arg() unless noted.

| Boot arg | Consumer (file:line) | Values / effect |
|---|---|---|
| plj110_bt | PLJ110Bluetooth.cpp:27; plj110_bluetooth.c:970 | ==1 registers PLJ110BluetoothTransport + /dev/cu.bluetooth; no hardware download |
| plj110_bt_init | plj110_bluetooth.c:979; kern_exec.c:9008 (bt term of MG epoch); candidate.py:196-198; settings_boot.py:13,49 | ==1 starts full session worker; rollback boot image sets 0 |
| plj110_bt_fc | plj110_bluetooth.c:442; candidate.py:83; settings_boot.py:13,49 | Android UART_FC enum: 0 none, 1 MTK SW; 2,3 ENOTSUP; >3 EINVAL (README:29-31) |
| plj110_bt_root | plj110_bluetooth_root.inc:298; candidate.py:177-179; settings_boot.py:14,44-52 | 0 off; 1 PID1 installs embedded payload; 2 restores .plj110-orig (PID 1 only, needs root FS writable) |
| plj110_bt_settings_diag | plj110_bt_settings_exec_env.inc:19; candidate.py:180-182; settings_boot.py:14 | ==1 injects PLJ110SettingsBTDiag.dylib into Preferences; default off |
| plj110_bt_audio_diag | plj110_bt_audio_exec_env.inc:19; candidate.py:183-185; settings_boot.py:14 | ==1 injects PLJ110BTAudioDiag.dylib into coreaudiod; default off |
| plj110_mgwipe | kern_exec.c:9011 (default 2), called at 9541 | 1 wipe cache once, no marker; 2 wipe only when epoch tuple changed; 3 like 2 but requires plj110_camera==2 else EINVAL; any other value is a no-op (9017-9019); mode 3 without plj110_camera==2 returns EINVAL (9020-9022) |
| plj110_ui, plj110_als, plj110_camera | kern_exec.c:9007-9010 | terms of the MG epoch string "mode=%d ui=%d bt=%d als=%d camera=%d" (9028-9029); ui==1, als==3, camera==2 |
| plj110_wifi_xo0..plj110_wifi_xo6 | plj110_bluetooth.c:438-439; candidate.py:204-213 | 7 uint32 words = 28-byte CONNXO record, first LE16 must be 0x19 |
| plj110_bt_hci_trace | plj110_bluetooth.c:78 (PE_parse_boot_argn) | HCI packets traced, default 400, 0 disables |
| plj110_bt_discovery | PLJ110Bluetooth.cpp:41 | service name "bluetooth" vs "PLJ110BluetoothBootstrap"; rejected by candidate.py:202 |
| plj110_bt_probe, plj110_bt_raw | candidate.py:202 | retired, rejected |
| plj110pl, plj110sl, plj110_wifi_power | settings_boot.py:20 | not Bluetooth; only dropped from the boot line to fit the length limit |

plj110_mgwipe files (kern_exec.c:8987-9029): cache /private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist and legacy /var/mobile/Library/Caches/com.apple.MobileGestalt.plist (8990-8995); marker /private/var/plj110/mg/refresh-capabilities-20261127 (9004) with temp suffix .plj110-bbfw-temp; UI marker refresh-ui2556-20261116; directory /private/var/plj110/mg. Purpose per README:44-53: force MobileGestalt to re-answer "bluetooth" (queried by CBXpcConnection init and BluetoothManager _attach).

| Sysctl | Defined | Type / meaning | Users |
|---|---|---|---|
| kern.plj110_bt_stage | plj110_bluetooth.c:40 | RD int; last session stage, not a ready flag | none in userland files read |
| kern.plj110_bt_boot | plj110_bt_serial.c:315 | RD int errno; ENXIO default, 0 only when full session DONE, EHOSTDOWN asleep, EBUSY transition | PLJ110Bootstrap16.c:37; PLJ110Vendor16.c:409 |
| kern.plj110_bt_note | plj110_bluetooth.c:598 | WR string, any caller; serial log line | PLJ110Bootstrap16.c:19; PLJ110SettingsBTDiag.c:47; PLJ110BTAudioDiag.c:95 |
| kern.plj110_bt_power | plj110_bluetooth.c:600 | RW int, any caller; 0 awake/resume, 1 asleep, 2 transition | PLJ110Bootstrap16.c:29,118; package.py:109; build.py:154 |

## 6. Environment variables

| Variable | Set by | Consumed by | Notes |
|---|---|---|---|
| BT_HCI_TRANSPORT=H4:POSIX | PLJ110BluetoothLaunch.c:34 (unset at 17) | stock bluetoothd (consumer address UNKNOWN) | selects POSIX H4 transport table (README:359-361); also build.py:163 transport_environment |
| PLJ110_BT_VENDOR=MT6653 | PLJ110BluetoothLaunch.c:35 (unset at 18) | PLJ110Vendor16.c:406-407 | opt-in for type-zero routing |
| DYLD_INSERT_LIBRARIES=/usr/lib/PLJ110H4Transport.dylib | PLJ110BluetoothLaunch.c:36 (unset at 16) | dyld | bridge injection into bluetoothd |
| PLJ110_BT_SETTINGS_DIAG=1 and DYLD_INSERT_LIBRARIES=/usr/lib/PLJ110SettingsBTDiag.dylib | kernel plj110_bt_settings_exec_env.inc:35-36 | PLJ110SettingsBTDiag.c:516 | only for exec path /Applications/Preferences.app/Preferences (20-21), only when plj110_bt_settings_diag==1 and the embedded dylib passes plj110_btr_check (4-15,30-34); skipped if env already contains DYLD_INSERT_LIBRARIES= or PLJ110_BT_SETTINGS_DIAG= (23-29); E2BIG if arg space short (37-38) |
| PLJ110_BT_AUDIO_DIAG=1 and DYLD_INSERT_LIBRARIES=/usr/lib/PLJ110BTAudioDiag.dylib | kernel plj110_bt_audio_exec_env.inc:35-36 | PLJ110BTAudioDiag.c:482 | only for exec path /usr/sbin/coreaudiod (20-21), plj110_bt_audio_diag==1, same skip/hash rules |

Kernel wiring: both injectors are static functions included at kern_exec.c:7372-7373, declared 400-401, called at 5858 and 5860 after plj110_ui_exec_env. There is no kernel injector for bluetoothd; its environment comes only from PLJ110BluetoothLaunch. Both injectors require plj110_early_is().

## 7. arm64-only assumptions in the C sources

| Assumption | file:line | What the code does |
|---|---|---|
| Build target | build.py:91,96,106,112,119 | every binary is built -target arm64-apple-ios16.0, ad-hoc signed (--sign -); no arm64e slice |
| CPU subtype lock | PLJ110H4Transport.c:201; PLJ110Vendor16.c:292 | requires CPU_TYPE_ARM64 and (cpusubtype & ~CPU_SUBTYPE_MASK)==0; comment: no PAC because the locked original is arm64 subtype 0, not arm64e |
| Inline asm / naked function | PLJ110H4Transport.c:126-143 | naked teardown_guard: adrp/ldr/ldr/cbz/ldr w/cbz/ldr/cbz/adrp/ldr/br x8 / ret, clobbers x8,plj110 only |
| Hand-encoded instructions | PLJ110H4Transport.c:169 (BL = 0x94000000 + imm26, +-128 MiB); PLJ110Vendor16.c:293 and PLJ110SettingsBTDiag.c:403 (LDR x16,#8 = 0x58000050, BR x16 = 0xd61f0200, inline 64-bit literal); PLJ110Vendor16.c:323 (NOP 0xd503201f), 532-541 (bridge aa1403e0, 580000b0, d63f0200 BLR x16, 580000b0, d61f0200) | unsigned absolute jumps; BLR/BR x16 carry no authentication |
| Trampoline = copy of first 4 prologue words + jump to native+16 | PLJ110Vendor16.c:297-299,307-314,316-325; PLJ110SettingsBTDiag.c:406-412 | only valid when those 4 words are PC-independent; success trampoline NOPs a CBNZ |
| Raw function pointers (slide+VA cast to C pointer, no ptrauth sign/strip) | PLJ110H4Transport.c:47,63,98-110; PLJ110Vendor16.c:60,66,99-105,120-122,168-169,184,209; PLJ110Capabilities16.c:68,78,81,84-85,151,236,240; PLJ110SettingsBTDiag.c:309,316,323,330,337,344,352,364 (originals[] = trampoline addresses) | calls target addresses computed as VA+slide |
| Raw pointers stored into process memory | PLJ110H4Transport.c:248-249 (serial_open/serial_close into the ops table); PLJ110Vendor16.c:549-570 (jump literals), 281 (callback slot 0x1008507b8); PLJ110BTAudioDiag.c:457-460 (GOT/lazy slot) | stored as plain unsigned addresses |
| Raw pointer reads of __DATA | PLJ110Vendor16.c:238 (config pointer 0x100863910); PLJ110Capabilities16.c:240 (0x10084f598); PLJ110H4Transport.c:72 (0x1008494e0) | read as plain uintptr_t |
| __builtin_return_address | none in any inspected source | not used |
| ObjC runtime calls | PLJ110SettingsBTDiag.c:84,101-109,143-152,177-182,194-197,213-217,232-247 (objc_getClass, class_getInstanceMethod/Variable, method_getTypeEncoding, ivar_getTypeEncoding, object_getIvar, method_setImplementation with raw (IMP), objc_msgSend cast) | swizzles 6 methods; reads BOOL ivars at raw ivar_getOffset (197) |
| ObjC type encodings with 64-bit sizes | PLJ110SettingsBTDiag.c:107,151,216,236,246 | "v16@0:8", "v24@0:8@16", "q16@0:8", "@16@0:8", return 'B' |
| Hard-coded struct layouts | PLJ110H4Transport.c:137 (table type word +0, slot +0x60); PLJ110Capabilities16.c:47-54 (descriptor stride 24, op at +2, mask at +4), 86 (model+0xa0), 256 (broadcaster+0x88); PLJ110Vendor16.c:47 (HCI config 12 B, bytes 7/8/9), 50-51 (host_credit 6 B), 127 (connection record byte [2]), 141 (metadata+4), 152 comment (H4 object+0xa), 265-267 (0x750 B VSC ops, 0x28 B bridge), 394 (descriptor stride 24), 416-418 comment (object+0x260 chip type, encoded by LDR w8,[x0,#0x260] = b9426008 in PLJ110Capabilities16.c:259) | all offsets are 20H392 specific |
| Pointer-width assumption | PLJ110Vendor16.c:23 (_Static_assert 8-byte vm_address_t); uint64 variadic args 99-106 | 64-bit only |
| Text patching model | PLJ110H4Transport.c:170-185; PLJ110Vendor16.c:504-602; PLJ110SettingsBTDiag.c:464-508 | vm_protect R/W/COPY, memcpy, sys_icache_invalidate, back to R/X; own 16 KiB-aligned __TEXT,__plj110tramp array of 4096 words (Vendor16:305-306; Settings:414-415) used for trampolines because RWX+COPY was refused (Vendor16:300-304) |
| Chained fixups not rewritten | PLJ110H4Transport.c:244-246; PLJ110Vendor16.c:374-375 | slots compared as resolved pointers; descriptor pointer fields skipped in compares |
| Classic symbol-table rebinding | PLJ110BTAudioDiag.c:419-441,430-431,457-460 | walks LC_SYMTAB/LC_DYSYMTAB indirect table, only __la_symbol_ptr and __got, vm_protect R/W (no COPY) |
| Blocks | build.py:114,120 (-fblocks); PLJ110BlueTool.c:61,65; PLJ110BTAudioDiag.c:43,192 | block handlers/appliers |
| dyld shared-cache-style addressing | PLJ110SettingsBTDiag.c:274-276,281-298,453 | each hook = per-image slide + preferred VA |

## 8. Re-derivation class roll-up (how each binding is found again)

- INS (instruction pattern): every PLJ110Vendor16.c edit and guard (31 + 32 sites), all PLJ110Capabilities16.c hook words (11), PLJ110H4Transport.c close contract and teardown guard, native call targets (0x10010ca98, 0x1001094ac, 0x1001163a4, 0x10014a4cc, 0x1000902c0, 0x1001c2344, 0x1001c2284, PLJ110Capabilities16.c setters), and the 4-word prologues of the 8 Settings hooks.
- LAY (vtable/struct layout): POSIX transport ops slots 0x100844168/178/180, transport table 0x100844850/+0x60, transport globals 0x1008441c8..0x100849520, HCI config 0x100863910/0x100863b20/0x10067684e, descriptor tables 0x1008448e0 and 0x100845198, supported-commands bitmap 0x100863938, credit tallies 0x10084f958/5e, vendor tables 0x10084ff20/0x100850030.., capability cache bytes 0x10085cba8..0x10085cd08, model/broadcaster offsets.
- STR (string xref): init-sequencer labels (0x1006ed9c7, 0x1006edbc0, 0x1006eddd5, 0x1006ede1a, 0x1006edee4, 0x1006edf25, 0x1006edf44, 0x1006edf8b, 0x1006edfed, 0x1006ee068), BT_HCI_TRANSPORT / "H4:POSIX", ObjC class/selector names in Settings diag, MG key "bluetooth", kBTAudioMsg* keys, com.apple.BTAudioHALPlugin.xpc.
- SYM (symbol/export lookup): 7 exported MobileBluetooth/libMobileGestalt hooks (dlsym in PLJ110SettingsBTDiag.c:444-457), 4 libxpc imports rebound by PLJ110BTAudioDiag.c:379-382, libxpc/CoreFoundation dlsym helpers.
- XPC (message contract): BlueTool kMsgId/kMsgArgs/script/RunBuiltinScript/RunCommand/result (PLJ110BlueTool.c), kBTAudioMsg* envelope (PLJ110BTAudioDiag.c).
- JOB (launchd job/plist): two job plists, launchd.plist cache, Settings.plist gate, job identity checks (launch_cache.py, package.py, build.py).
- N/A: PLJ110Bootstrap16, btctl, kernel sysctl/IOKit ABI, cu.bluetooth, PLJ110_SERIAL_CANCEL_READ, boot-arg plumbing, candidate.py/settings_boot.py orchestration.

## 9. UNKNOWN / not read

- UNKNOWN: image name for UUID 433BD22D-8355-342F-BA34-D2471DC01CB0 (holder of BTSDevicesController); where stock bluetoothd parses BT_HCI_TRANSPORT; how the native status values 0x4b1/0x4b5/0x65 were derived; meaning of flag byte 0x10086391c; owning function of edit 2 (0x100166c74); exact count of files in the kernel-embedded root payload (generated plj110_bt_root.inc not read; README:231-236 says "four new files", which is stale against the 6 binaries in BINARIES); whether Settings.plist is installed by a given candidate (depends on --settings-original).
- Not read (outside the listed sources): root_header.py, stage*.py, preflight_settings_diag.py, STAGING.md, test_settings_*.py, test_btaudio_diag.py, hfs_target.py, range_fs.c, kernel plj110_bt_session/hardware/download sources, plj110_bluetooth_root.inc body, plj110/build/boot-device.json, no disassembly of any Apple binary (all VAs, words and offsets above are as written in the sources).
