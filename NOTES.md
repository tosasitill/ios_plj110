# ios-sweet / X9 当前交接（2026-11-27）

项目在 OPPO Find X9（PLJ110 / OP5E17L1，MT6993，16 KiB 页）上由 LK 启动 SWEET XNU，运行 iOS 16.7.16（20H392 / D22）用户态。当前重点是蓝牙开关、通话注册与失败定位、短信存储和投递。

## 1. 当前状态

- **NativeMetal V2 Phase 3–6 并行推进（中断，WIP 提交）**（2026-12-07，分支 `feat/native-metal-v2`；用户要求省额度后停手，全部未编译 ObjC/内核、未上机）。合同 `x9/metal/NativeV2/docs/p4-p6-contract.md`。host Mesa 改用 `/root/ref/mesa/build-x9`（opengl=true 才有真 libnir）。**编译器**：AIR→NIR→Valhall 可在 host 出二进制；头文件改名 X9NMC_* / ABI 2；Format-v3 缓存+NMAIRPK1、6 种 meta shader 已实现；unit test 6 项失败（含 cache key 只哈希选中函数的 bug），smoke 结束时 stack smashing 未查；缺 cache/capi 测试、x9nm_compile/x9nm_seedpack 工具、ios 交叉构建、primelist 脚本。**Rust**：schema 全部 P4/P5 payload（abi_minor 2，bind stage 枚举叫 X9nmBindStage）、cs.rs/formats_v14.rs/ring.rs；**未做**：desc.rs、emitter（draw/dispatch/blit 仍整批拒绝）、x9nm_record.h、x9nm.h Phase 4 段、pipelines/encode/descriptor heap/SUBMIT_PLAN 接线——OE 的 ObjC 已按合同调用这些，故 ObjC 目前必然编不过。**内核 P5**：ALLOC/PRESENT/RELEASE_SCANOUT、flip 队列、display timeline，host 夹具通过；LK slot 3 未在硬件用过。present.rs 已写未编译；X9NMV2Present.mm、docs/present.md（90Hz 结论）未做。**ObjC**：Encoders/Compiler/Library/Pipelines/States/ArgumentEncoder/FunctionTables/ParallelDeferred 已写。**P6**：reconcile 扩到 28 表、build-native-metal.py（2001+ 无 PanVK）+ 产物检查脚本；X9Metal.m/SweetX9Compute 下线和 x9/metal/README.md 重写未做。下一步先补 R 的缺口，让 run_host_checks.sh 重新全绿。
- **NativeMetal V2 Phase 3–5 进度**（2026-12-07，分支 `feat/native-metal-v2`，用量用尽时中断；全部未编译 ObjC/内核、未上机）。已合入并推送：`1891c26d` 由 `tools/gen_mali_desc.py` 从 Mesa v14.xml 生成的 Rust 描述符/CS 打包器（147 个结构），572 组向量与 Mesa C pan_pack 逐位一致；`docs/binding-model.md` 规定了着色器绑定约定。`f476b996` 内核 v2：SUBMIT_PLAN（区间转 x9dc 延迟 clean，流转 v1 提交）、group lease（`x9_group_lease`，只在 `x9_metal_native=1` 时默认开，置 0 回到 held 模型）、全局 tiler heap 上限（`x9_tiler_heap_mb`，native=1 时默认 256 MiB，legacy 线默认关，因为 PanVK 每个 queue 声明 128 MiB），以及对应的 caps2 字段。**未完成**：`x9/metal/NativeV2/cpp/` 是中断的 AIR→NIR→Mali 移植（子代理被停止，未提交，状态未核验）；P4 CSF emitter 子代理也被停止，它在 schema/emit.rs/mali/ 下的改动未核验、未提交，用 `git status` 查看；P5 present 仍是拒绝状态，计划改为参照 legacy `NativeMetalAPISupplement.inc`：完成回调里状态为 Completed 才 present；ALLOC_SCANOUT 仍返回 Unsupported（显示后端 `X9DisplayBackend.inc` 只认已注册的 scanout_phys）；P6 未开始。下一个真机验收项不变：r2001 + `x9_metal_native=1`，期望日志 `X9 RENDER LEASE: group lease ON`、`X9 RENDER TILER: global tiler heap limit 256 MiB`、`X9 NMV2: selftest PASS`。
- **NativeMetal V2 Phase 2 资源层**（2026-12-07，分支 `feat/native-metal-v2`；仍只在 Linux 服务器做 host 侧工作，未连 Mac、未构建、未上机）。Rust `x9nm-plan/src/resource.rs`：纯逻辑部分，包括 heap 子分配（256 B 原子粒度，含 makeAliasable 和 placement）、带上限且按 fence 放行的 BO 池、purgeable 状态机、ResidencySet、脏区间合并、Mali v14 纹理布局（linear 行和 slice 都按 64 B 对齐；u-interleaved 16x16 按 Mesa `pan_layout.h` arch≥7）、IOSurface root/shadow 规划和 seed 跟踪、YCbCr 分平面。`x9nm-ffi/src/device/resources.rs` 接到 Device：BO 的分配、导入和映射；≤8 KiB 的小 buffer 走 256 KiB slab，节省内核每客户端 8192 个映射；资源要等引用它的所有提交都完成才释放；提交失败的资源永久隔离，不复用也不释放；Empty 状态重新分配时保持原 GPU VA；内存压力时修剪池并丢弃 Volatile 资源。ObjC++ 新增 `objc/X9NMV2Resources.mm`（Buffer/Texture/Heap/SurfaceRoot/ResidencySet 和设备方法 category）与 `objc/X9NMV2Internal.h`。跨进程 SharedEvent 用 IOSurfaceSharedEvent 承载，内核 `x9_surf_events` 未开时诚实返回 nil。内核新增 ABI v2：`SweetX9RenderV2.inc`，记录头 `X9RenderABIv2.h` 由 schema 生成；实现了 QUERY_CAPS2、IMPORT_IOSURFACE_ROOT（只接受调用进程自己映射过的 surface，复用 ImportHost 全部检查）、RESIDENCY_COMMIT（校验句柄）和 FENCE_TIMELINE 查询；SUBMIT_PLAN、ALLOC_SCANOUT 仍返回 Unsupported。`SweetSurface` 加了 `sweet_surface_task_mapping`。对账：361 selectors (356 from NativeMetal), 100% classified: {'holder': 40, 'real': 275, 'honest-no': 46}; by phase {'P1': 266, 'P2': 25, 'P3': 42, 'P4': 14, 'P5': 9, 'P6': 5}; implemented now 75。host 检查全过：Rust 40 项，内核 v2 宿主夹具 `x9/tools/tests/x9_render_v2_host.cpp`。**未验证**：ObjC++ 和内核改动都还没编译过，需要 Mac。**下一个真机验收项**仍为 r2001 加 `x9_metal_native=1`，日志 `~/NNN.txt` 期望出现 `X9 NMV2: device published … kernel_abi=2`（新内核）和 `X9 NMV2: selftest PASS`；新线的绘制要等 Phase 3/4。
- **NativeMetal V2（Mali）直达重写，Phase 1 骨架**（2026-12-07，分支 `feat/native-metal-v2`，worktree `.worktrees/native-metal-v2`，基线 main `63916065`；只在 Linux 服务器上做了 host 侧工作，未连 Mac、未构建、未上机）。参照 UniXNU/NativeMetal `f884d7ea`（克隆在服务器 `/root/ref/NativeMetal`）。新代码在 `x9/metal/NativeV2/`：四份合同 `schema/*.schema`（唯一来源，`tools/gen_schema.py` 生成 C 头与 Rust 绑定，`--verify` 用 cc offsetof 和 Rust offset_of! 做三方比对，182 行一致）；Rust `x9nm-plan`（CommandPlan arena 与带校验的读取器、fence/event 表、VA 分配器、CSF 编码，编码与内核 `x9_render_cs.inc` 逐位比对）和 `x9nm-ffi`（26 个 `x9nm_*` 导出）；ObjC++ `objc/X9NativeMetalV2.mm`（动态 `_MTLDevice` 子类 `X9NMV2MetalDevice`、CommandQueue/CommandBuffer/Event/SharedEvent，壳对象永生）和 `objc/X9NMV2Backend.mm`（唯一 IOKit 接缝）。队列不再对应 CSG：每设备一个 render group，队列是 planner 里的 FIFO。空命令缓冲生成 1 个 NOP 的真实 CSF 提交（内核外包 CALL/WAIT/SYNC_SET64）。event 支持“先等后发”的挂起、同队列按提交顺序、CPU signal 释放。fence 等待默认 30 s，env `NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS` 钳到 1–120 s。编码器、资源、编译、present 都诚实拒绝并计数，不做假 stub。Device 对账表 `docs/reconciliation/MTLDevice.tsv`：340 个 selector（参照 356 行声明，去重后 337 个）100% 归类（real 258 / holder 40 / honest-no 42），当前已实现 44 个，`ios16` 列待从 iOS 16.7 SDK 或 dyld cache 补。host 检查 `x9/metal/NativeV2/tools/run_host_checks.sh` 全过（Rust 测试 22 项，mock 内核按 SweetX9RenderService v1 校验规则实现）。General 侧只改三处：factory 读到 `x9_metal_native=1` 时走新线；`NativeMetalBridge.rs` 加 `extern crate x9nm_ffi`（一个 bundle 只能有一份 Rust 运行时）；`build-general-metal.py` 编译两个新 .mm 并跑 schema/header 检查。**未验证**：ObjC++ 与构建脚本改动尚未在 Mac 上编译（Metal 前端要从主 checkout 构建，合并前需先在主 checkout 临时验证）；新线插件 revision 从 2001 起，尚未出包。**下一个真机验收项**：r2001 插件加 mailbox，boot-args 加 `x9_metal_native=1`，日志 `~/NNN.txt` 应出现 `X9 NMV2: device class built`、`X9 NMV2: device published gpu_id=0xe8800010 … kernel_abi=1`、`X9 NMV2: selftest PASS empty=4 waiter=4 event=1` 和 `X9 RENDER GROUP: created`；这个模式下界面不走 GPU 合成，属预期（Phase 3/4 之前新线不能 draw）。之后是 Phase 2 资源层。

- **APFS 根下 GPU 未启用（卡顿主因）**（2026-11-29，只读复核 478–482 日志，源码 HEAD `7d750298`）：五次 APFS 启动均报 `X9 RENDER EXTERNAL: missing/mismatched path=/System/Library/Extensions/X9GeneralMetal284.bundle/Info.plist errno=2; discovery disabled` 和 `X9 UPDATE: install result errno=2`。482 全程 `X9 GPU GOV util_avg=0%`、GPU 停在 390 MHz，`gpu_done_presents=0`，界面全部由 CPU 合成，`X9 DISPLAY cadence` 显示 copies 约 13–18 次/s，单次 copy_avg 3.1–3.8 ms。CPU 多数时间请求 500 MHz（触摸下限仅小核 1300 MHz）。源码链：新 APFS System 卷由不含插件的 clone 复制，PID 1 在 APFS 窗口内调用 `x9_update_install`。errno=2 只可能来自 `x9_update_install.inc` 的头部 magic/identity 不符（`sweet_x9_update_read` 只返回 EINVAL/EIO）。main 内核 allowlist 仍为 rev 284（identity `be9cd3a1…`），11-27/28 构建过 r286/r287/r288（含 round2/round3）插件包。推断 mailbox 现存的是其中某一版，未读设备确认。修复需要一对匹配的插件包与内核 allowlist：从 main 重建插件，重新生成 allowlist，打包 APFS 候选，在 Android 下用 `x9/mailbox/update.py` 写入 mailbox 后再刷写。该组合未上机，也是 soft-budget（`c4f8b79e`）、heap aging（`92f82b4d`）与 round3 scope 修复（`cd3cb578`）首次合并验收。无设备操作。

  **r289 修复候选与 mailbox 已写入**（同日，基线 `79f4efbd`）：PanVK 构建目录此前由已删除的 `.worktrees/main-call-integration` 配置，增量构建因找不到该处的 `build-env/bin/python3.13` 失败（失败日志移到 `x9/out/gpu-plugins-r289-fail-ninja/`）。改用 `--panvk full` 在主检出路径下 `meson --reconfigure` 后完整重编 601 步，runtime 采用 `metal2vulkan-963f-gpu-m3`，35 个补丁（含 0105 heap aging），stamp ok。前端含 priming 代码和 primelist。插件包 11 个文件，payload 53,403,648 B，identity `2e4a3ef5…`，与重新生成的内核 allowlist 一致。APFS 候选使用与 482 相同的参数，只把插件版本换成 289。内核、预链接、打包均 exit 0，`x9/out/apfs-gpu-r289-r1/boot.img` 17,813,504 B，预链接 71,430,144 B。经用户授权，经网络 adb `10.20.0.1:38551`（PLJ110、`_b`、boot_completed=1、root）执行 `python3 -u x9/mailbox/update.py --serial 10.20.0.1:38551 x9/out/gpu-plugins-r289`，exit 0。root、扩展盘与 BBFW preflight 均通过，物理 userdata 为 `/dev/block/sdc100`。先失效标记，写入全部 53,403,648 B 并逐段读回，再提交标记。设备停在 Android，尚未刷写 boot。上机验收依次看：`X9 UPDATE: payload installed`、`X9 RENDER EXTERNAL: active plugin=X9GeneralMetal289` / `native discovery armed`、`X9 GPU GOV util_avg` 非零、`gpu_done_presents` 增长，以及有无 DeviceLost、`submission uncertain`、`RENDER MEM: soft-budget`、`x9-prime: begin`。

  **483 实机**（同日，`cede0830`）：经授权，USB 唯一 adb `3B15A200HFQ00000`（PLJ110、`_b`、boot_completed=1，网络 adb 此时 offline）`adb reboot bootloader` exit 0。确认唯一 fastboot、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`。启动唯一 `python3 -u x9/tools/usb-live/usb_log.py --apple-mux --quiet --output ~/483.txt`（会话 77299），`fastboot -s "$id" flash boot_b x9/out/apfs-gpu-r289-r1/boot.img`（17,813,504 B）及 `fastboot -s "$id" reboot` 均 exit 0。4.211 s 首次检查缺文件（APFS 窗口安装前），6.077 s `X9 UPDATE: payload installed and verified from reserved mailbox`，6.498 s `native discovery armed`（X9GeneralMetal289）。14.782 s SpringBoard adapter active。priming：SpringBoard 37.588 s `finished=8 failed=0 made=2`，backboardd 41.550 s `finished=8 failed=0 made=72`（25.6 s）。GPU util 12–33%，`gpu_done_presents` 增长；30 个 cadence 窗口平均 55.6 copies/2 s（约 28 次/s），482 为 27–37 次/2 s，copy_avg 约 2.7 ms。截至 148.9 s 无 DeviceLost、submission uncertain、CSF/MMU fault、硬预算拒绝或 panic。backboardd（pid 59）75.869 s 起触发 soft-budget（used 936,755,200 B，累计 soft=220，可恢复），之后 used 降到 579 MiB 再回升到 838 MiB，但 old30s 从 455 MiB 持续增长到 565 MiB，heap aging 未见回收 30 s 以上的留存集，与 A 镜像 168 s 预算死亡同族，长时运行风险未排除。用户手感及长时稳定性待确认，logger 保持运行。

  **483 整机卡死**：用户报告卡死，日志在 269.042 s 中断，此前最后一条事件为 268.858 s backboardd 13 MB 分配成功。最后一个窗口 268.405–268.409 s 显示 GPU 66 个作业、failed=0、29.5 fps、0 丢帧、enqueued=completed=6794，温度 65 °C。全程无 panic、DeviceLost、submission uncertain、CSF/MMU fault 或硬预算拒绝。此时 CoolMarket 在运行，软预算累计 528 次（可恢复），old30s 达 707 MiB。之后设备仍以 iPhone 身份枚举，但 USB 日志请求 libusb -7/-1 超时，usbmuxd 0 台，判断为内核级挂死。与 445/451/452/453/479 的无 panic 整机挂死同型，其中 479 GPU 未启用，因此现有证据不能归因于 GPU。现有手段无法取证：SweetWatchdog 只接受签到、从不复位；shim 读取上次启动 console 尾部的代码已 `#if 0`（diag8 判定不可靠），设备不会自行复位，也不会留下现场。用户手动进入 fastboot，主机只读确认唯一 fastboot、`is-userspace: no`、`current-slot: b`，停止 logger 并封存 `~/483.txt` 5,995,426 B，未重启。下一步要补挂死取证：软 lockup 检测（定时打印各核 PC 与持锁）或启用硬件看门狗，使挂死能复位并留下 TOPRGU/pstore 记录。

  **lockup 检测候选 R1**（同日，分支 `feat/lockup-detector`，基线 `3dea08d0`）：新增 `x9/kernel/src/osfmk/arm64/x9_lockup.inc`，由 `sleh.c` 包含；纯判定头为 `x9_lockup_policy.h`。每次中断记录本核最后中断时间。定时器中断还记录被中断的 PC/LR、模式、线程和栈（最多 12 帧，只在本线程内核栈内回溯）。每核有 500 ms 的 `TIMER_CALL_LOCAL` 心跳。判定规则：其他核 ≥3 s 无中断报 HARD，附该核最后一次采样并补发 no-op IPI；同一非 idle 线程连续 ≥4 s 在内核态且未切换报 SOFT；USB 日志线程 ≥3 s 未循环报 USB，附其保存栈和 wait_event。之后由中断上下文提供无锁 EP0 应急服务，只答描述符、GET_STATUS/GET_CONFIGURATION 和日志帧，其余一律 STALL。mode 3/0 两个 worker 均已接入，mode 0 应急时屏蔽重启进 bootloader 的请求。输出绕过 printf 锁直接写日志环，并镜像到 pstore。`x9_lockup` 默认 3（bit1 检测，bit2 应急泵），`=0` 全部关闭，不占 boot-args 空间。主机 `SDKROOT="$(xcrun --sdk macosx --show-sdk-path)" python3 -I x9/lockup/test_lockup_policy.py` 1/1（判定头），`git diff --check` exit 0。中断路径和 EP0 应急泵只能实机验证。下列命令内核、预链接、打包均 exit 0，新代码无新增告警。插件 allowlist 仍为 r289，无需写 mailbox。镜像 `x9/out/apfs-lockup-r1/boot.img` 17,817,600 B，预链接 71,430,144 B，参数与 483 相同。无设备操作。上机先看 `X9 LOCKUP: armed`，卡死后看 HARD/SOFT/USB 行及各核表，读法见 [lockup README](x9/lockup/README.md)。

  **484 实机**（同日，`bd6e676c`）：经授权，主机确认唯一 fastboot `3B15A200HFQ00000`、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`。启动唯一 `python3 -u x9/tools/usb-live/usb_log.py --apple-mux --quiet --output ~/484.txt`（会话 80144），`fastboot -s "$id" flash boot_b x9/out/apfs-lockup-r1/boot.img`（17,817,600 B）及 `fastboot -s "$id" reboot` 均 exit 0。0.645 s `X9 LOCKUP: armed mode=3 … pump=on slide=0x0 stext=0xfffffe0007004000 cpus=8`；slide 为 0，报告中的地址可直接对照未滑动内核。5.695 s `native discovery armed`（插件已在卷上，未重新安装）。11.427 s SpringBoard adapter active。至约 60 s，除 armed 外无 LOCKUP 行，无 DeviceLost/panic。armed 行前缀与另一核未完成的行交错，显示为 `X9X9 LOCKUP`，原因是日志环跨核不保证整行原子，属外观问题。待用户复现卡死，logger 保持运行。日志在 605.977 s（GUI heartbeat swap_id=11913）突然结束，全程只有 armed 一条 LOCKUP 行，也没有 shutdown/reboot/panic 记录。之后主机看到唯一 fastboot（`is-userspace: no`、`current-slot: b`、`boot_b` 64 MiB），推断为用户按键进入 fastboot，尚待用户确认。logger 已停止，`~/484.txt` 封存 18,608,923 B。准备回 Android 写入 r290 mailbox 时，`fastboot flash boot_b /Users/tosasitill/boot.img` 被 Claude Code 自动权限检查拒绝，未执行，设备仍停在 fastboot。

  **原生 Metal 快速路径 Phase 0**（同日，只读分析 484 的 0–348 s，未写驱动代码）：结论暂为 no-go，见 [Phase 0 报告](docs/graphics/native-fastpath-phase0-20261129.md)。交互窗口实测串行链共 14.1 ms，构成如下：翻译层 commit→vkQueueSubmit 2.0 ms（14%），CPU 缓存维护 3.3 ms（23%），GPU 完成等待 5.0 ms（36%），显示 CPU 拷贝 3.6 ms（25%）。呈现帧率中位数 32.5、p10 13.4。commit 之前的编码时间未测，编码超过 10.1 ms/cb 时翻译层才占多数。补测需要：前端最小计数（默认关，需 r290 插件加 mailbox），boot-arg `x9t x9gt=1`（加后 589/607 B），以及按三场景分段的会话。同时观察到，用户说的“还是很卡”有两个与翻译层无关的实测原因：backboardd 自约 88 s 起卡在软预算线（880–944 MiB，old30s 升到 868 MiB），纹理创建被拒 3,256 次（OutOfMemory），15 个命令缓冲 endEncoding 失败；交互时大核和超大核几乎一直请求 500 MHz（`x9sched` 默认 0）。上游 steelbrain/metal2vulkan 已领先我们的 `963f0e64` 共 7,961 个提交。brunostjohn 公开文档未描述原生 Tegra Metal 驱动，也未发布帧率数据。仓库内 `gpu/no_fallback_test.py` 写明 fallback 已删除，与文档矛盾。

  **Phase 0 补测候选 r290**（同日，用户选择补测）：已确认 metal2vulkan 在每次编码调用时立即录制 Vulkan 命令，runtime `recorder/mod.rs` 注释原文为 “The encoders record … at each call, on the program's thread”，所以 commit→submit 只覆盖了很少一部分翻译 CPU。前端新增 `X9ENC()`：在四个编码器类和创建编码器的 42 处 `nmb_*` 调用上计时，同时统计命令缓冲从创建到 commit 的墙钟时间。每 2 s 输出一行 `X9 FRONTEND encode: … encode_us per_cb_us max_call_us open_avg_us`。该计数只在 `x9t` 打开时生效，关闭时每次调用只多一次静态 bool 判断。构建前 render 套件 `test_x9_render_defaults.py` 10/10，heap aging 6/6，limits 2/2，构建后复跑相同，lockup 1/1，`git diff --check` exit 0。`x9/kernel/generated/x9_bt_root.inc` 是 11-28 的 APFS 蓝牙 payload，482–484 均带它构建，为保持单变量予以保留。下列命令使用 Homebrew python3.15，均 exit 0。插件 r290 的 payload 为 53,420,032 B，identity `138d1f68…` 与内核 allowlist 一致。前端无新增告警，runtime 树构建前后 diffstat 相同（124 个文件，35 个补丁，stamp ok）。启动镜像为 `x9/out/apfs-phase0-r290-r1/boot.img`，17,797,120 B，预链接 71,430,144 B，参数为 484 加 `x9t x9gt=1`，boot-args 589/607 B。**mailbox 目前仍为 r289，main allowlist 已改为 r290**：此后从 main 打的候选必须先写入 r290 mailbox，否则 GPU 会关闭。无设备操作。

  **485 实机 / Phase 0 补测**（同日，`8931afdb`）：经用户授权，在唯一 fastboot（`is-userspace: no`、`b` 槽、`boot_b` 64 MiB）上执行 `fastboot -s "$id" flash boot_b /Users/tosasitill/boot.img` 及 reboot，exit 0；该命令第一次被自动权限检查拒绝，用户回复后重试通过。Android 唯一 adb、PLJ110、`_b`、boot_completed=1、有 root。`python3 -u x9/mailbox/update.py --serial "$id" x9/out/gpu-plugins-r290` exit 0：preflight 全部通过，`/dev/block/sdc100`，写入 53,420,032 B 并逐段读回。`adb reboot bootloader` exit 0，再次核对三项，启动唯一 logger `~/485.txt`（会话 82802），`fastboot flash boot_b x9/out/apfs-phase0-r290-r1/boot.img` 及 reboot exit 0。5.522 s `X9 UPDATE: payload installed`，5.856 s r290 `native discovery armed`，10.546 s SpringBoard，10.695 s `GPUTS ON`。用户分三段操作，设备时间为：静置 180.3–226.0 s，滑动 226.0–270.8 s，开 App 270.8–291.4 s（约 20 s）。每个命令缓冲的编码时间：滑动 15.5 ms（535 次调用），开 App 11.1 ms；commit→submit 分别为 2.2 / 3.5 ms。GPU 实际执行 12.1 / 5.8 ms，pickup 与 notice 均小于 0.1 ms，kernel wait 几乎全部是 GPU 执行。缓存维护 2.9 / 2.6 ms，显示拷贝 3.3 / 3.1 ms，呈现帧率中位数 32.8 / 29.2。按串行链计，翻译层在滑动中占 49%，在开 App 中占 55%，为单项最大；编码超过预设阈值 10.1 ms，**按预设标准 go**。但测量时大核和超大核一直停在 500 MHz，翻译是纯 CPU 工作，频率会放大它，因此进入 Phase 1 前先做 `x9sched=7` 单变量对照。对照镜像已构建：`x9/out/apfs-phase0-r290-sched7/boot.img` 17,797,120 B，boot-args 599/607 B，内核源码与插件不变，mailbox 无需重写。开 App 段 OutOfMemory 拒绝 634 次。详见 [Phase 0 报告](docs/graphics/native-fastpath-phase0-20261129.md)。485 日志在约 380.8 s 结束，全程只有 armed 一条 LOCKUP 行。用户要求回 Android；`python3 -u x9/tools/ios-reboot-bootloader-usb --apple-mux` 报 “configured X9 05ac:12a8 absent for 60s” exit 1，未发出请求，此时设备已在 fastboot（推断为用户手动进入）。用户确认 484 也是手动进入 fastboot。logger 已停止，`~/485.txt` 封存 10,118,625 B。经授权，核对唯一 fastboot、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000` 后，执行 `fastboot -s "$id" flash boot_b /Users/tosasitill/boot.img` 及 reboot，exit 0。唯一 adb 显示 PLJ110、`_b`、boot_completed=1。设备停在 Android，mailbox 为 r290；`x9sched=7` 对照尚未上机。

  **486 实机 / `x9sched=7` 对照**（同日，`8b567e60`）：经授权，唯一 adb PLJ110/`_b`/boot_completed=1，`adb reboot bootloader` exit 0。核对唯一 fastboot、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`。启动唯一 logger `~/486.txt`（会话 84000），`fastboot flash boot_b x9/out/apfs-phase0-r290-sched7/boot.img` 及 reboot exit 0。7.722 s 出现 `X9 SCHED: x9sched=7 cpu_policy2=1 scene_steer=1 gpu_coord=1`。用户分三段操作，设备时间为：静置 40.4–107.2 s（本轮静置段并不空闲，命令缓冲 16.6/s，不能与 485 对比），滑动 107.2–133.3 s，开 App 5 次 133.3–158.0 s。与 485 对比，滑动的编码耗时 15.5→10.2 ms/cb，帧率中位数 32.8→43.7（最低 20.4→29.4），平均延迟 18.0→11.4 ms；开 App 的编码 11.1→6.5 ms，帧率 29.2→36.3。GPU 执行时间不变（12.3 / 6.0 ms）。翻译层在串行链中的占比降为 41%（滑动，与 GPU 执行的 40% 持平）和 47%（开 App），已不过半，**Phase 0 最终结论 no-go（暂缓）**。先做更便宜的三项：①`x9sched=7` 经稳定性验证后改为默认开；②GPU 调频在交互时停在 858 MHz（上限 1716），利用率约 55%，低于 80% 目标所以不升频；③backboardd 显存滞留，开 App 段被拒 1,454 次。做完后再复测翻译层占比。至 158 s 只有 armed 一条 LOCKUP 行，无 DeviceLost/panic/uncertain。logger 保持运行。见 [Phase 0 报告](docs/graphics/native-fastpath-phase0-20261129.md)。

  **sched 默认、交互 GPU 提频与显存压力通知候选**（同日，基线 `f15df6dc`，用户指示“1 默认开，然后做 2 和 3”）：
  ① `x9sched` 默认改为 15。bit1/2/4 已在 486 实测；`x9sched=7` 复现 486，`=0` 逐字回到旧行为。尚未做 10 分钟重度使用稳定性验收。
  ② 新增 bit8，见 `x9sched_gpu_target_pct`：interact 场景下 GPU 调频的目标利用率由 80% 改为 40%。485/486 滑动时利用率 54–59%，但 858×55/80 低于 858 MHz 下限，GPU 始终停在下限，每帧 GPU 执行约 12.3 ms。推断改后会稳定在约 1.18 GHz，尚未上机。主机 sched harness 新增 11 项断言，通过。
  ③ backboardd 显存滞留。486 中 pid 58 的原生对象约 2,700 个，其中约 2,650 个超过 30 s，合计 600–700 MiB；被拒的多为 16/8 MiB 堆块，共 4,889 + 2,746 次。heap aging 只回收空块，所以收不回来。
  20H392 QuartzCore 导入了 `_dispatch_source_type_memorypressure`，但每进程 1 GiB 的预算是本驱动自己定的，系统层面不会出现内存压力，CA 的清理回调一直没有被触发（属推断）。
  修改：内核渲染服务在用量达到预算 3/4 时给 owner 发 `NOTE_MEMORYSTATUS_PRESSURE_WARN`（≥10 s 一次），软预算拒绝时发 CRITICAL（≥5 s 一次）。发送由 thread_call 内核线程用 root 凭据调用 `kernel_sysctlbyname("kern.memorystatus_vm_pressure_send")` 完成，只作用于该 pid 的 EVFILT_MEMORYSTATUS knote。新增日志 `X9 RENDER MEM: pressure note pid= level= errno=`，LIVE 行新增 `pressure=` 字段。`x9_gpu_pressure=0` 关闭。
  验证：render 套件 11/11（新增 1 项源码断言），heap aging 6/6、limits 2/2、lockup 1/1、sched 1/1 均通过，`git diff --check` exit 0。
  构建：候选 `x9/out/apfs-sched15-pressure-r1/boot.img` 17,797,120 B，内核、预链接、打包均 exit 0，新代码无新增告警。参数为 486 去掉 `x9sched=7`（走默认值 15）并保留 `x9t x9gt=1`。插件仍为 r290，无需写 mailbox。无设备操作。
  上机看点：`X9 SCHED: x9sched=15 … gpu_interact=1`；滑动时 `X9 GPU GOV actual` 高于 858000、GPUTS exec 下降；出现 `pressure note … errno=0` 后，LIVE 的 used/old30s 是否回落，OutOfMemory 拒绝次数是否下降。

  **487 实机**（同日，`7d761552`）：经授权，用户手动进入 fastboot，主机核对唯一 fastboot、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`。封存 `~/486.txt`（11,976,039 B），全程只有 armed 一条 LOCKUP 行。启动唯一 logger `~/487.txt`（会话 85846），`fastboot flash boot_b x9/out/apfs-sched15-pressure-r1/boot.img` 及 reboot 均 exit 0。6.952 s 打印 `x9sched=15 … gpu_interact=1`。分段：静置 37.5–79.8 s，滑动 79.8–132.9 s，开 App 自 132.9 s 起。滑动时 GPU 调频升到 idx 7 = 1534 MHz，被固件热限制 `limits=7` 封顶（486 时停在 858 MHz），温度 79–80 °C。
  **压力通知无效**：4 次全部 `errno=1`。该 sysctl 在找不到目标 pid 的 EVFILT_MEMORYSTATUS knote 时返回 1（“none registered”），也就是 backboardd 没有注册可以通知的 knote，CA 的清理回调没有被触发。
  **用户报告冻结**：149.7 s 起 backboardd 连续出现 DeviceLost。系统本身仍在运行（日志持续到 182 s 以上），属于界面 GPU 失效，不是内核挂死。因果链如下：
  ① 143.5 s 打开 CoolMarket，backboardd 顶在软预算线，used 942 MB，16/8 MiB 分配被拒（errno=12，可恢复）。
  ② 146–149 s 出现 18 次 “failed GPU command retained … ownership uncertain”。LIVE 的资源数为 1,981（145.6 s）→ 2,408 → 4,070（149.659 s），最后 2 s 内分配 1,720 次，合计 109 MiB，平均 64 KiB，与 PanVK 私有 slab（flags 0x40 WB_MMAP）大小一致；mappings=4,070，上限 `X9_RENDER_KERNEL_MAPPINGS`=4096。
  ③ 149.707 s 一次 98,304 B 的 bind，X9RenderMap 返回 `kIOReturnNoMemory`（0xe00002bd）。来源是 `X9RenderPageTable.cpp` 预检阶段 `leaf()` 分配不到页表，表池 `table_limit`=1152；常驻（attached）地址空间按设计从不回收空表，所以表数只增不减。预检失败时没有写入任何叶子项，内核侧可以干净恢复。
  ④ PanVK 的 `call()` 只把 Allocate/ImportHost 的 ENOMEM 视为可恢复，于是 `X9 PANVK FAILED: line=281` 把整个设备标记为失败，此后所有调用返回 EIO（errno=5），最终 DeviceLost。
  即使放大页表池，映射表（4,070/4,096）也会紧接着耗尽。GPU 提频是否加快了这次分配爆发无法单独区分（486 被拒 1,454 次但没有触发 DeviceLost）。logger 保持运行。

  **映射余量修复候选 `apfs-map-headroom-r1`**（同日，基线 `c063fa42`，用户要求“查完直接刷”）：内核在分配和导入时，若 `mapping_count+128 ≥ 4096` 或空闲页表 `< 64`（新增 `x9_render_vm_tables_free`），就以可恢复的 `kIOReturnNoMemory` 拒绝，记录 `X9 RENDER MEM: map-headroom … tables_free=`，LIVE 行加 `headroom=`，可用 `x9_gpu_map_headroom=0` 关闭。这样失败停在 PanVK 已经当作可恢复处理的分配阶段，不会再走到会导致致命失败的 Map。已知局限：常驻（attached）地址空间仍不回收空页表，一旦触到页表余量线，之后的新分配可能长期被拒（可恢复，但会画不全）。根治需要在 TLB 失效保护下做常驻回收，或让 PanVK 在批内首个 Map 失败时按可恢复处理，均未做。压力通知改为默认关（`x9_gpu_pressure=1` 才开启），因为 487 证明送不到。GPU 交互提频与 `x9sched=15` 保持不变。render 套件 12/12（压力通知断言改为 opt-in，新增 headroom 断言），sched/heap aging/limits/lockup 均通过，`git diff --check` exit 0。`x9/out/apfs-map-headroom-r1/boot.img` 17,797,120 B，内核/预链接/打包 exit 0，新代码无新增告警，参数与 487 相同，插件仍为 r290。

  **488 实机**（同日，`f774b00f`）：经授权，用户手动进入 fastboot，主机核对三项后封存 `~/487.txt`（17,893,286 B）。启动唯一 logger `~/488.txt`（会话 86976），`fastboot flash boot_b x9/out/apfs-map-headroom-r1/boot.img` 及 reboot 均 exit 0。用户报告“还是卡”。日志显示：49.175 s backboardd 首次触发软预算（893 MiB，soft=9），此后 2 s 窗口内分别新增 900 次（247 MiB）和 1,336 次（369 MiB）分配，映射数 1,948→3,968。51.037 s 起 map-headroom 拒绝（tables_free=666，瓶颈是映射表而非页表）。此后所有 LIVE 窗口均为 `alloc=0 rel=0`：既分配不到也不释放，old30s 87→595 MiB；帧率由 57 降到 0（56–75 s 只有零星帧）。全程无 DeviceLost/PANVK FAILED，即 headroom 修复把致命失败变成了停滞。
  推断：软预算只拒 ≥4 MiB 的块，迫使 metal2vulkan 改为逐资源小分配，几秒内打满 4,096 项映射表。下一个单变量候选是 `apfs-budget2g-r1`：488 内核源码不变，boot-args 改为加 `x9_gpu_client_mb=2048`，并去掉 `x9t x9gt=1`（600/607 B），`boot.img` 17,797,120 B，exit 0。iOS 可用 RAM 为 `0x26f2a0000`（约 9.7 GiB）。用来验证 backboardd 的工作集是否在 2 GiB 以内封顶。logger 保持运行。

  **489 实机**（同日，`a7eeea67`）：经授权，用户手动进入 fastboot，核对三项后封存 `~/488.txt`（8,803,670 B）。启动唯一 logger `~/489.txt`（会话 87716），`fastboot flash boot_b x9/out/apfs-budget2g-r1/boot.img` 及 reboot exit 0，`budget=2048MiB` 生效。用户报告“还是卡”。**这次预算从未触发**（soft=0），但 52.695→54.710 s（拼多多启动）backboardd 原生资源（wc）由 1,302 增至 2,864；该窗口新增分配 1,747 次（161 MiB，平均约 92 KiB，≥4 MiB 的只有 4 次），释放 95 次。此后每 2 s 净增约 270–280，old30s 由 86 升到 802 个。60.761 s 映射 3,968/4,096，触发 map-headroom（累计 8,774 次），之后 `alloc=0 rel=0`，帧率在 67 s 后降到 0–19。无 DeviceLost。
  结论：卡死的直接原因是 **小块 GPU 分配只增不减，打满每进程 4,096 项映射表**，与字节预算无关，2 GiB 无效。PanVK 对普通图像/缓冲的 `requiresDedicatedAllocation` 为 false，metal2vulkan 会把它们池化到 4–64 MiB 块里（`memory.rs` 中 dedicated 只在 `Fit::Apart` 或大于半块时成立），所以这些小块更可能是 PanVK 私有 BO（命令流或描述符 slab）未被回收（推断）。
  下一步二选一或同时做：①内核 LIVE 行按尺寸和 BO flags（EXEC/NO_MMAP/WB_MMAP）统计窗口分配，确认来源（仅改内核）；②把映射上限从 4,096 提到 16,384（内核、PanVK 表和页表池同时提高，需要插件 r291 与 mailbox，有线性扫描的性能代价），只能延后撞墙。logger 保持运行。

  **泄漏分类候选 `apfs-leakshape-r1`**（同日，用户选择先查来源）：内核 LIVE 报告在资源数 ≥1,024 或发生拒绝时，追加一行 `X9 RENDER LIVE-SHAPE`。该行把存活的原生（非导入）资源按大小分为 ≤16K/64K/256K/1M/4M/>4M 六档，再按可执行（着色器或命令内存）、CPU 可见（曾映射给用户态，即 PanVK 私有池或主机可见块）、纯 GPU 三类分开，每格输出 live(old30s)。只记日志，不改策略。参数与 488 相同，不带测量开关，预算恢复默认 1 GiB，`x9sched` 默认 15。插件仍为 r290。内核/预链接/打包 exit 0，新代码无新增告警，render 12/12、sched 1/1，`git diff --check` exit 0。`boot.img` 17,797,120 B。复现方法：开机后打开拼多多，看爆发窗口里哪一格暴涨且 old30s 不降。

  **490 实机**（同日，`36a8c1b6`）：经授权，用户手动进入 fastboot，核对三项后封存 `~/489.txt`（6,496,260 B）。启动唯一 logger `~/490.txt`（会话 88686），`fastboot flash boot_b x9/out/apfs-leakshape-r1/boot.img` 及 reboot exit 0。用户打开拼多多后卡死。94.812 s LIVE-SHAPE：`le64K=0/3309/0(0/1934/0)`，即 16–64 KiB、CPU 可见、非可执行的原生 BO 存活 3,309 个，其中 1,934 个超过 30 s；其他格基本不变。93.962 s 映射表 3,968/4,096，map-headroom 拒绝了一次 `X9 PANVK PRIV: alloc size=16384 flags=40`（0x40 = `PAN_KMOD_BO_FLAG_WB_MMAP`，errno=12），随即 `texture refused: DeviceLost`，没有 PANVK FAILED。也就是说 PanVK 把私有分配失败直接上升为设备丢失。
  **根因（读源码确认）**：PanVK 的 `panvk_pool_reset` 把命令缓冲用过的私有 BO 放回 command pool 的 cs/desc/varying/tls/tls_big 空闲链表，永不归还；`vkTrimCommandPool` 未实现，RESET_RELEASE 只清 tls_big，metal2vulkan 也从不销毁或 trim 命令池。一次峰值（拼多多）之后，slab 永久占住映射表。
  **修复 `14-panvk-bo-pool-trim.patch`**：reset 时每条空闲链表最多保留 32 个，其余 `panvk_priv_bo_unref`，走现有的“解除 VA 映射再释放”路径。补丁已加入两个 PanVK 构建脚本，完整构建脚本顺带补上缺失的 13。
  **构建（均 exit 0）**：插件 r291，payload 53,420,032 B，identity `d11ff353…` 与 allowlist 一致；补丁“Applied”且 `panvk_mempool.c` 无新告警，runtime diffstat 不变。候选 `x9/out/apfs-boptrim-r291-r1/boot.img` 17,797,120 B，参数同 490（含 LIVE-SHAPE 诊断、默认 1 GiB、x9sched 15）。render 12/12、heap aging 6/6、limits 2/2、sched 1/1、lockup 1/1。**mailbox 仍为 r290**，上机须先回 Android 写入 r291 mailbox，否则 GPU 关闭。logger 保持运行。

  **491 实机**（同日，`28bc5dc2`）：经授权，用户手动进入 fastboot，主机核对三项后封存 `~/490.txt`（9,598,118 B）。刷 Android 恢复镜像并重启，exit 0。确认 PLJ110/`_b`/boot_completed=1/root 后，`update.py` 写入 r291（53,420,032 B，逐段读回），exit 0。`adb reboot bootloader` 后再次核对三项，启动唯一 logger `~/491.txt`（会话 90189），刷入 `apfs-boptrim-r291-r1` 并 reboot，exit 0。5.739 s 显示 r291 安装完成，native discovery armed。用户反馈“没卡死，但帧率太低”。33.226 s 一次 64 KiB PRIV 分配被拒后，backboardd 发生 SIGSEGV（far 0），随后以 pid 278 重启（此前 485–490 均无 backboardd CRASH）。pid 278 的 `le64K=0/2785/0(0/2785/0)`：2,785 个 CPU 可见的 16–64 KiB BO 全部超过 30 s。之后持续在 1 GiB 硬预算附近被拒（累计 21,067 次，纹理被拒 1,388 次）。各 20 s 平均帧率为 17–46。
  **说明 PanVK 的空闲链表上限只是部分修复**：读 metal2vulkan `spares.rs` 可知，命令池“在设备存活期间永不释放”，归还时不 reset，只在被重新取用时 reset。每个备用池都保留其最大一次录制所用的 PanVK 私有 BO，空闲链表上限因此不会生效。上游当初删除备用池上限，是为了规避 NVIDIA 驱动 615.71 在 destroy 时挂起，与 PanVK 无关。
  **修复 `0106-x9-bound-spare-command-pools.patch`**：备用池最多 16 个，超出的最旧池走拆设备时同一条 `release_in_section` 路径销毁，PanVK 随之释放其全部 BO。`build-general-metal.py` 的补丁序列加入 0106。用 `cp -cR` 克隆 gpu-m3 树得到 `metal2vulkan-963f-r292`，校验原戳为 35 补丁后打上 0106，并按脚本算法写入 36 补丁戳。
  **构建（均 exit 0）**：插件 r292，payload 53,440,512 B，identity `be6800f5…` 与 allowlist 一致，“36 patches (stamp ok)”。候选 `x9/out/apfs-spares-r292-r1/boot.img` 17,797,120 B，参数同 491。render 12/12、heap aging 6/6。mailbox 须写入 r292。

  **492 实机**（同日，`88a6721e`）：经授权，用户手动进入 fastboot，核对三项后封存 `~/491.txt`（16,546,219 B），随后刷 Android、写入 r292 mailbox（53,440,512 B 逐段读回）、`adb reboot bootloader`、核对三项、启动唯一 logger `~/492.txt`（会话 91907）并刷入 `apfs-spares-r292-r1`，以上均 exit 0。8.485 s 显示 r292 已激活。用户报告卡死。
  **结果**：常驻泄漏减半，`le64K` 的 old30s 稳定在约 1,475（491 为 2,785）。但 268–270.5 s 出现突发：新增 1,320 个 64 KiB slab，映射数到 3,835；270.7 s 达到 3,968，触发 map-headroom，PRIV 64K/16K 分配被拒，随后 DeviceLost。突发期间这些 slab 都在使用中（不是缓存），即在途命令缓冲数 × 每个命令缓冲的 slab 数。
  **候选 `apfs-map8k-r293-r1`**：内核 `X9_RENDER_KERNEL_MAPPINGS` 与 PanVK `X9_PANVK_MAX_MAPPINGS` 均由 4096 改为 8192，页表 `table_limit` 由 1152 改为 2304（backing 上限约 36 MiB）。context 与 `RenderKernelContext` 均为堆分配（IOMallocZero），每进程约多占 1 MB。render 套件新增“两侧上限一致”断言，现为 13/13。插件 r293（runtime 用 r292 树，36 补丁）payload 53,440,512 B，identity `8c148c9c…` 与 allowlist 一致，镜像 17,797,120 B，构建均 exit 0。mailbox 须写入 r293。logger 保持运行。

  **493 实机**（同日，`a3573c61`）：经授权，用户手动进入 fastboot，核对三项后封存 `~/492.txt`（16,127,821 B）。刷 Android、写入 r293 mailbox（53,440,512 B 逐段读回）、回 bootloader 并再次核对三项，启动唯一 logger `~/493.txt`（会话 94177），刷入 `apfs-map8k-r293-r1` 并 reboot，以上均 exit 0。6.747 s r293 激活。用户报告卡死。
  **GPU 内存线已稳住**：全程无 DeviceLost、无 backboardd CRASH、无 PANVK FAILED。231.3 s 时 backboardd 映射 3,879/8,192，887 MiB，soft=13，`le64K=0/3026/0(0/2942/0)`。挂死前 10 s 帧率 49–58 fps。
  **卡死是内核级整机挂死**：日志停在 231.998 s，之后 USB 日志请求报 libusb -7，主机判定 disconnected，Mac 仍枚举为 iPhone。等待 20 s 无新数据，**lockup 检测器没有任何报告送出**（只有 armed 一行），说明当时可能没有 CPU 在处理定时器中断，或者应急 EP0 在 mux 模式下无法送出。与 445/451–453/479/483 同型。挂死前最后 1 s 的子系统各次不同（493 为 CELL WDS 与 PANVK，483 为 WIFI RADIO，479 只有 TOUCH），没有共同诱因。
  推断：TOPRGU 启动时 MODE=0x17d，其中 bit3（IRQ 模式）置位，超时只产生中断而不复位，所以挂死后设备永不自动重启。下一步建议让 TOPRGU 进入复位模式，挂死后自动复位，回 Android 读取 MTK lastpc/pstore（slide=0，PC 可直接对照符号）。设备保持挂死状态，logger 保持运行。

  **493 续**：`~/493.txt` 中共有三次启动。第 1 次在 231.998 s 挂死。第 2 次（shim 段在第 34193 行，TOPRGU STA=0，非看门狗复位）运行到 328.328 s 再次挂死，挂死前帧率 56–60，无 DeviceLost。第 3 次只有 shim 段，之后 USB 上不再出现设备。
  两次挂死前 GPU 调频都在密集提交：第 1 次 226→230 s 的 commits 302→332，频率在 1066/1430/858 MHz 间切换；第 2 次 324→328 s 的 commits 396→422，频率在 858↔1716 MHz 间切换。这是 bit8 交互目标 40% 造成的振荡（升频后利用率跌破目标又降频）。486（未开 bit8，GPU 基本停在 858 MHz）运行 670 s 无挂死。
  推断：GPU 忙时频繁 DVFS 可能卡死整颗 SoC。但 479（GPU 未启用）同样挂死过，所以不可能是全部原因。
  单变量对照候选 `apfs-map8k-sched7`：内核源码和插件与 493 相同，只在 boot-args 加 `x9sched=7`（关闭 bit8），588/607 B，`boot.img` 17,797,120 B，exit 0。mailbox 维持 r293，无需重写。

  **回 Android**（同日，用户要求“先回安卓”）：用户手动进入 fastboot。停止 logger 并封存 `~/493.txt`（12,243,800 B）。核对唯一 fastboot、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000` 后，执行 `fastboot -s "$id" flash boot_b /Users/tosasitill/boot.img` 及 reboot，均 exit 0。等待约 3.5 min，USB 上没有任何设备（adb、fastboot、ioreg 均为空），网络 adb `10.20.0.1:38551` 也找不到。Android 启动未确认，没有重试或其他设备操作，待用户查看屏幕。`apfs-map8k-sched7` 对照尚未上机。

  **用户已连上 Android；要求以 Android 端为参考，继续修 GPU 调频与 HEVC/HEIF 解码。**
  **GPU 调频滞回 `apfs-gpuband-r293-r1`**：参考 OPPO mt6993 GED loading-based 策略（`.local/references/oppo-modules-dt-mt6993/kernel/kernel_device_modules-6.12/drivers/gpu/mediatek/ged/src/ged_dvfs.c` 第 456–480 行与 3355–3432 行：high=100-margin(30)，low=high×f[i+1]/f[i]，区间内保持，≥95 升 5 档，<20 降 2 档）。新增 `x9sched_gpu_wanted_khz`：bit8 的 interact 场景下利用率在 25–55% 时保持，超出时按 util=40% 请求频率；其他场景及 bit8 关闭时行为不变。sched harness 共 124 项断言，用 485/486 风格的抖动负载模拟：旧逻辑 40 tick 切换 40 次，新逻辑 1 次，稳定在 1248 MHz。render 13/13，`git diff --check` exit 0。仅改内核，插件仍为 r293（mailbox 已是 r293）。`boot.img` 17,797,120 B，参数同 493（默认 x9sched=15），exit 0。尚未上机。

  **HEVC/HEIF 现状复核**（同日）：493 日志里只有 `X9 VCP FDT: … layout qualified (not READY)`，以及相机桥注册的软件 HEVC（`software HEVC registration=0`）；硬解链路未启用。`docs/hevc-ios-bridge.md` 的分阶段计划卡在 P0（VCP residency 只读探针），P0 之前的候选从未上机。冷启动 owner 的三个回调仍按设计 fail-closed（`docs/hevc-cold-owner-todo-20261127.md`）。HEVC 原生路径另需 Android 同版 `/vendor_dlkm/lib/modules/mtk-vcodec-dec.ko` 与 `mtk-vcodec-common.ko` 原件，历史交接要求单独授权只读 ADB 获取，其他任务的授权不沿用。
  **P0 候选 `apfs-vcp-p0-r293`**：基于当前 main（含 GPU 滞回带，插件 r293），boot-args 加 `x9_vcp_probe=20`（init 时报告一次，20 s 后再报告一次；零写入、零 SMC），`boot.img` 17,797,120 B，exit 0。上机需重写 mailbox 为 r293，当前 mailbox 已是 r293，因此只需刷 boot。尚未上机。

  **Android 解码驱动原件**（同日，用户授权只读 ADB 获取这两个模块）：唯一 adb，PLJ110，`_b`，指纹 `OPPO/PLJ110/OP5E17L1:17/CP2A.260605.016/B.46c413f-20895a6-20bdbdd:user/release-keys`。shell 用户无权读 `/vendor_dlkm`，改用 `adb exec-out su -c cat` 只读拷出。`mtk-vcodec-dec.ko` 607,352 B，sha256 `4de1ff25…`，Build ID `a5f63a89…`；`mtk-vcodec-common.ko` 172,288 B，sha256 `de863471…`，Build ID `aca80985…`。本地 sha256 与设备一致，两个模块在 `/proc/modules` 中均为 Live，vermagic 为 6.12.69-android16-6。符号未剥离，含 `vdec_vcp_reset/decode/init/deinit/ipi_send`、`vcp_dec_ipi_handler` 等。原件与 `evidence.json` 存放在 `.local/x9/hevc/android-vcodec-20261129/`（0600，已 gitignore），未做其他设备写入。

  **494 实机**（同日，`4f1bbc5f`）：经授权，唯一 adb（PLJ110/`_b`/boot_completed=1）`adb reboot bootloader` exit 0，核对唯一 fastboot、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`。启动唯一 logger `~/494.txt`（会话 98347），`fastboot flash boot_b x9/out/apfs-vcp-p0-r293/boot.img` 及 reboot 均 exit 0。日志只有 shim 段（61,523 B），最后几行为 `phys base=0x100000000 / mem size=0x27fa00000 / entry va=0xfffffe000817e488`，之后没有任何 XNU 行，USB 上 2 min 以上无设备。493 的三次启动都进入了 XNU。该候选相对 493 只新增 GPU 调频滞回（只改频率计算，且在用户态之后才运行）和 `x9_vcp_probe=20`。探针在 `sweet_x9_ufs` 原生根盘初始化阶段运行，早于 XNU USB worker；它会读 HWV、`0x1c00d04c`（语义未证实）以及 VCP 保留 DRAM `0xbd200000`（可能受 EMI MPU 保护）。**推断**：探针读取导致早期挂死，尚无证据。XNU 控制台会镜像到 pstore，回 Android 后读 `/sys/fs/pstore` 可确认停止位置（先例 `.local/pstore-453`），该读取需要授权。GPU 滞回的上机验证因此未进行。设备挂死，logger 仍在运行。

  **494 根因（用户屏幕 panic，已确认）**：屏幕显示 `panic(cpu 0 caller 0xfffffe0008159378): pmap_remove_options(): pmap 0xfffffe000…5730 start 0xfffffe3b6e95c000 end 0xfffffe3b6e97e000 @pmap.c:4357`，发生在 bsd_init 的 dlil_init 期间。这段范围的长度恰为 0x22000，即探针 `ml_io_map(0x31c00000, 0x22000)` 之后的 `ml_io_unmap(m, 0x22000)`。原因：XNU 的 `ml_io_unmap` 把参数原样交给 `pmap_remove/kmem_free`，而 `io_map` 映射的是整 16 KiB 页并返回 base+页内偏移，0x22000/0x1000/0x200 都不是页的整数倍，结束地址落在页中间就 panic。panic 出在 unmap 而不是读，所以 HWV 读取本身没有挂住总线（推断前文的“读取导致挂死”被否定）。
  **修复**：新增 `probe_unmap`，用页对齐后的 base 和页取整后的 len 解除映射，替换探针内全部 8 处 `ml_io_unmap`。树内其他调用点：`X9_DSP_SHARED_MAP_BYTES`=0x44000，是 17 页，无问题；`x9_ipi_dma` 的 `map_bytes` 在运行时计算，未改，留待核对。
  候选 `apfs-vcp-p0-r293-r2`：参数同 494，`boot.img` 17,797,120 B，exit 0，新代码无新增告警。pstore 已不需要读取。

  **495 实机**（同日，`7fa9f8ea`）：经授权，核对唯一 fastboot、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`，封存 `~/494.txt`（71,928 B）。启动唯一 logger `~/495.txt`（会话 99473），`fastboot flash boot_b x9/out/apfs-vcp-p0-r293-r2/boot.img` 及 reboot 均 exit 0。日志仍只有 shim 段（61,373 B）。用户屏幕显示 `panic(cpu 0 caller 0xfffffe0008ab1cc4): vm_map_delete(…, 0xfffffe300013c000, 0xfffffe3000160000): Attempting to remove permanent VM map entry … [0xfffffe300002c000:0xfffffe300402c000] @vm_map.c:7948`。该范围长 0x24000，即 HWV 窗口 0x22000 取整后的大小：页对齐修复已生效，但启动早期 `ml_io_map` 的窗口位于永久 io_map 区（64 MiB 永久条目），`ml_io_unmap` 根本无法释放。树内其他 X9 驱动都是映射后常驻。
  **修复 r3**：探针改为 `probe_map` 缓存，每个 (pa,size) 只映射一次，最多 16 项，实际 13 项，供延迟报告复用，不再 unmap（`probe_unmap` 为空操作）。`x9_vcp_bus.c`/`x9_dsp_shared.c`/`x9_ipi_dma.c` 也调用 `ml_io_unmap`，若其映射同样来自启动早期的 io_map 区，存在同类风险，未改、待核对。用户在 logger 运行中中断了后续工具调用，logger 已停止，`~/495.txt` 封存为 61,373 B。候选 `x9/out/apfs-vcp-p0-r293-r3/boot.img` 17,801,216 B，exit 0，新代码无新增告警。设备状态待用户确认。

  **496 实机**（同日，`a5c41a6a`）：经授权，核对唯一 fastboot、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`，启动唯一 logger `~/496.txt`（会话 224），`fastboot flash boot_b x9/out/apfs-vcp-p0-r293-r3/boot.img` 及 reboot 均 exit 0。日志仍只有 shim 段（61,523 B），logger 已停止。用户屏幕显示 `panic(cpu 0 caller 0xfffffe0008ac8ccc): Synchronous exception taken while SP1 selected at pc 0xfffffe000830de0c, lr 0xfffffe000830dde4`，esr 0x9782008a（EC 0x25，同级数据中止），far 0xfffffe7941ca4000，x10=0xbd200008，x9=0x1000。用 r3 预链接内核的 llvm-nm 对照，pc 与 lr 都在 `_report`（0xfffffe000830d5e0 起）内：HWV 与 `0x1c00d04c` 已读过，`ml_io_map(0xbd200000)` 成功，但第一次读取 VCP 保留 DRAM 就中止。推断这块 tinysys 保留区受 EMI MPU 保护，AP 不可读。
  **修复 r4**：VCP DRAM 读取默认关闭，需显式加 `x9_vcp_probe_dram=1` 才读。不读 DRAM 时，结论只按两核 halt 状态给出（running → A；均 halted → B 或 C），不再在无证据时判为 C。候选 `x9/out/apfs-vcp-p0-r293-r4/boot.img` 17,801,216 B，exit 0，新代码无新增告警。cfg/mbox/SMMU 的读取仍只在 HWV 证明 MM_INFRA ON 时进行，SRAM 仍需显式开启。

  **497 实机 / HEVC P0 首次取得数据**（同日，`bd1a1c47`）：经授权，核对唯一 fastboot、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`。启动唯一 logger `~/497.txt`（会话 1052），`fastboot flash boot_b x9/out/apfs-vcp-p0-r293-r4/boot.img` 及 reboot 均 exit 0。用户确认系统正常；5.544 s r293 active，7.786 s `x9sched=15`，11.668 s SpringBoard，至 56 s 无 DeviceLost。
  探针两次报告一致（1.547 s init，21.339 s delayed）：
  - **HWV**：ack=e3fc0000、sta=0、backup1=0，MM_INFRA ON+idle。
  - **vcp_pwr_ack(1c00d04c)**：0x80f0010c，语义未证实。
  - **cfg 寄存器**：cfg0 +70=0，cfg1 +70=4（H1 halt）；两核 GPR1/2/3（+44/48/4c）全为 0。
  - **mailbox**：vcp0/1/2 与 mmup0/1 的 recv(+10c) 全为 0，没有 READY 锁存。
  - **MM SMMU**：idr0=80f363f、cr0=0、strtab=0、cmdq=0，AP 侧看不到已初始化的 owner。
  **解读**：探针最后一行按 halt 位判为“A: running”，但这一判定缺乏支持。Android `reset_vcp` 在 op6/op3 释放前必须写 GPR1/2/3（reserved 基址/大小/logger），而本次 GPR 全为 0，mailbox 也没有 READY。推断 LK 没有按 Android 流程释放 VCP，固件没有在运行；core 处于复位前或复位中时，+70 的 halt 位不代表运行。DRAM 不可读，所以 B（已装、停住）与 C（未装）仍无法区分。下一步按设计 §5 是只读探测 TCM（`x9_vcp_probe_tcm=1`），或改为 DRAM 复制路径；任何写入、SMC、复位都需要单独取证和授权。
  GPU 滞回在 15–56 s 的 9 个窗口内 commits 由 5 增至 31（idx 44/53 之间），属于开机期，交互验证待用户使用后统计。logger 保持运行。

  **497 整机挂死**：用户报告卡死。日志停在 136.915 s，之后 USB 请求 libusb -7，lockup 检测器无报告。全程无 DeviceLost、PANVK FAILED 或 backboardd CRASH；backboardd 为 1,949 个映射、769 MiB，soft=0。挂死前帧率 57.3/53.3，最后一个窗口降到 3.5；**GPU 已空闲**（134.9→136.9 s util 0%，390 MHz）。122–137 s 每 2 s 的 commits 增量为 2–9，493 挂死前约 15/2 s，说明滞回带确实减少了振荡。最后 0.3 s：AegirPoster[355] SIGABRT，pid 356 重启后反复打开和关闭渲染上下文，日志随即停止。在 483、493（两次）、479 挂死前 2.5 s 内都找不到渲染上下文开关或 CRASH，所以 AegirPoster 不是共同诱因。
  **结论**：GPU DVFS 振荡不是挂死的（唯一）原因。挂死时 GPU 空闲，滞回后仍会挂死，479 在 GPU 未启用时也挂死过。前文“频繁 DVFS 卡死 SoC”的推断被削弱。这类挂死已出现 9 次以上，lockup 检测器从未送出报告，说明所有 CPU 都停止处理中断，或者 mux 模式下的应急 EP0 送不出数据。下一步回到看门狗复位加 lastpc 取证。设备挂死，logger 仍在运行。

  ```sh
  env PATH=/opt/homebrew/opt/llvm@22/bin:$PATH X9_HOMEBREW=/opt/homebrew /opt/homebrew/bin/python3.15 -I \
    x9/build/build.py plugins --revision 290 --runtime-source .local/x9/work/x9-metal-render/metal2vulkan-963f-gpu-m3 --name gpu-plugins-r290
  env X9_HOMEBREW=/opt/homebrew /opt/homebrew/bin/python3.15 -I x9/build/scripts/build-usb-prelink.py apfs-phase0-r290-r1 --apfs \
    --root-manifest .local/x9/apfs/provision-20261128/full-system-r1-adopt/root-manifest.json \
    --boot-config x9/out/finder-connect-input/boot-device.json \
    --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1 --boot-arg x9_usb=3 --boot-arg x9t --boot-arg x9gt=1
  ```

  ```sh
  env X9_HOMEBREW=/opt/homebrew /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I \
    x9/build/scripts/build-usb-prelink.py apfs-lockup-r1 --apfs \
    --root-manifest .local/x9/apfs/provision-20261128/full-system-r1-adopt/root-manifest.json \
    --boot-config x9/out/finder-connect-input/boot-device.json \
    --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1 --boot-arg x9_usb=3
  ```

  ```sh
  env PATH=/opt/homebrew/opt/llvm@22/bin:$PATH X9_HOMEBREW=/opt/homebrew /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I \
    x9/build/build.py plugins --revision 289 --panvk full \
    --runtime-source .local/x9/work/x9-metal-render/metal2vulkan-963f-gpu-m3 --name gpu-plugins-r289
  env X9_HOMEBREW=/opt/homebrew /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I \
    x9/build/scripts/build-usb-prelink.py apfs-gpu-r289-r1 --apfs \
    --root-manifest .local/x9/apfs/provision-20261128/full-system-r1-adopt/root-manifest.json \
    --boot-config x9/out/finder-connect-input/boot-device.json \
    --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1 --boot-arg x9_usb=3
  ```

- **强制自动亮度候选 R1**（2026-11-29，基线 `e0a36342`，源码 `10eb94cd`）：482 的 APFS Data 在 2.658 s 临时挂载成功，3.966 s 旧 seed 只确认键存在，未读取其布尔值。新增 `x9_cb_seed=2`，PID 1 在 Data 已挂载的窗口将标准 XML 或二进制 CoreBrightness plist 的根键 `DisplayBrightnessAuto` 设为 true。二进制修改保留其他键和共享布尔对象，沿用原文件备份和原子替换，已为 true 仅记日志。默认模式同前，`=0` 禁用。CoreBrightness 的 MobileGestalt ALS 能力门控独立存在，482 未证实实际取值。下轮先核对 `X9 CB SEED: DisplayBrightnessAuto` 的原值和结果，再对照遮挡/照射时的 ALS lux 与面板背光。

  `python3 -I x9/display/test_autobright_seed.py` 15/15，`git diff --check` exit 0。沿用 482 Finder 配置和 APFS 清单，内核、预链接、打包均 exit 0。镜像 `x9/out/apfs-force-auto-brightness-r1/boot.img` 17,813,504 B，预链接 71,430,144 B。无设备操作。

  ```sh
  env X9_HOMEBREW=/opt/homebrew /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I \
    x9/build/scripts/build-usb-prelink.py apfs-force-auto-brightness-r1 --apfs \
    --root-manifest .local/x9/apfs/provision-20261128/full-system-r1-adopt/root-manifest.json \
    --boot-config x9/out/finder-connect-input/boot-device.json \
    --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1 --boot-arg x9_usb=3 --boot-arg x9_cb_seed=2
  ```

- **482 / 环境光传感器复核**（2026-11-29，源码 HEAD `32851dce`，实机镜像源码 `0f10a516`）：只读 `rg -ni 'TCS3720|X9 ALS|X9 PROX|ambient-light|DetectionMode|CoreBrightness|X9 CB SEED|X9 MGWIPE|SCP.*READY' ~/482.txt` exit 0，采集快照 3,371,717 B，末尾 231.764 s。1.256 s 注册 ALS IOHID 服务，4.175 s SCP READY，4.801 s 枚举 AMS TCS3720 type 116，4.842 s ENABLE 成功，4.895–6.854 s 向 IOHID 派发 MTK 实测 45、4、3、18、3、0 lux。源码确认派发日志按序号和照度跳变限频，末条记录不能判定停报。CoreBrightness 偏好含 `DisplayBrightnessAuto` 键，现有日志未验证其值、用户态消费、开关显示或背光随照度变化。无设备操作。

- **Core B 生命周期候选**（2026-11-29，基线 `6fb8cd57`，源码 `1d80207d`）：按原厂双核顺序，新增 `x9_dsp_dual=1` Gate。FDT 资格通过才注册 B mbox2/3，现有管理员 `dsp-boot` 在 A 真 READY 后借共享票据启动 B。B 独立校验 READY/core ID/代际，仅提交 core-local START/STOP，B 停止和退还引用之前 A 不 reset/off。B STOP 失败保留票据。SLB 与完整固件运行时仍未接齐，不能用 READY 推断 PCM。开启 Gate 不会自动启动 DSP，试验镜像关闭媒体扬声器和开机麦克风自检供管理员操作，去掉 Gate 保持原 A 路径。

  主机 `SDKROOT="$(xcrun --sdk macosx --show-sdk-path)" python3 -I x9/audio/test_adsp_core_b.py` 1/1 exit 0，覆盖 A/B 顺序、A READY 超时、B READY 超时、B START/STOP 失败、唤醒与共享票据保留；`git diff --check` exit 0。沿用 482 Finder UDID 与同一 APFS 清单，删掉板级默认 ALS/Prox 显式值，boot-args 606/607 B。内核、预链接和打包全 exit 0。`x9/out/apfs-voice-adsp-core-b-r1/boot.img` 17,809,408 B，预链接 71,430,144 B。无设备操作。待上机先确认 B 注册，再用已授权的管理员入口记录 A/B READY 和反序停机。历史 DSP 启动硬挂仍需判别。

  ```sh
  env X9_HOMEBREW=/opt/homebrew /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I \
    x9/build/scripts/build-usb-prelink.py apfs-voice-adsp-core-b-r1 --apfs \
    --root-manifest .local/x9/apfs/provision-20261128/full-system-r1-adopt/root-manifest.json \
    --boot-config x9/out/voice-adsp-core-b-input/boot-device.json \
    --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1 --boot-arg x9_usb=3 --boot-arg x9_voice_diag=1 \
    --boot-arg x9_dsp_dual=1 --boot-arg x9_spk_boot=0 --boot-arg x9_mic_boot=0
  ```

- **通话音频双核路由**（2026-11-29，基线 `77955401`，源码 `6bac2f6e`）：原厂 AP 内核生成 task-info，双核主通话 scene 0 选 B，SUB scene 19 选 A。shim 两遍校验本次 LK 的 provider phandle、A 0/1、B 2/3。XNU 在 `x9_voice_diag=1` 下报告真实布局与选中核的缓存 transport/READY 状态。当前只有 core A owner，未开启 DSP launch、SpeechOn 或 PCM。已找到同版 DSP 原件归档，见 [通话音频链](docs/call-voice-audio-chain-20261127.md)。下一步为 core B 电源/邮箱与 READY owner 以及原厂启动资源回调，需考量早期 DSP 启动硬挂。479 拨号卡死仍无进入采样点证据。

  主机 `SDKROOT="$(xcrun --sdk macosx --show-sdk-path)" clang -std=c11 -Wall -Wextra -Werror -include string.h -I x9/shim -Wl,-dead_strip x9/out/voice-adsp-route-input/check-route.c -o x9/out/voice-adsp-route-input/check-route` 和运行 harness 均 exit 0，覆盖 FDT 正例、错通道、错 phandle、短记录、错 cell 数、场景 A/B 与缺资格拒绝。初次未指定 SDK 的链接器报 SDK 27.2 tapi 不识别 arch，指定 SDK 已通过。现有 `test_voice_usip.py`、`test_call_probe.py` 各 1/1，`git diff --check` exit 0。boot-args 599/607 B，沿用 482 Finder 配对输入，省略板级默认 `x9_torch=3`。内核、预链接和打包全 exit 0。`x9/out/apfs-voice-adsp-route-r1/boot.img` 17,809,408 B，预链接 71,430,144 B。未执行设备操作。

  ```sh
  env X9_HOMEBREW=/opt/homebrew /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I \
    x9/build/scripts/build-usb-prelink.py apfs-voice-adsp-route-r1 --apfs \
    --root-manifest .local/x9/apfs/provision-20261128/full-system-r1-adopt/root-manifest.json \
    --boot-config x9/out/voice-adsp-route-input/boot-device.json \
    --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1 --boot-arg x9_usb=3 \
    --boot-arg x9_voice_diag=1 --boot-arg x9_call_probe=1
  ```

- **482 / Finder 连接修复 R1 实机**（`4ccea8c7`）：经授权，设备已在 fastboot。确认唯一 bootloader、b 槽、64 MiB `boot_b`，封存 481（5,503,828 B），启动唯一 `python3 -u x9/tools/usb-live/usb_log.py --apple-mux --quiet --output ~/482.txt`（会话 17667）。执行 `fastboot -s "$fb_id" flash boot_b x9/out/apfs-finder-connect-r1/boot.img`（17,805,312 B）及 `fastboot -s "$fb_id" reboot`，均 exit 0。482 在 8.322 s 先连通本机 lockdownd 监听（等待 7,438 ms），8.607 s 配置 Apple USB，8.692 s 第一条 Mac 回环连接，9.897 s SpringBoard adapter active。Mac QueryType exit 0，USB iSerial 和实际 UDID 一致，实测 GetValue(BoardId)=6、ChipID=0x8015、D22AP/20H392。过程中 Mac 曾对 62078 和 installation_proxy 报连接拒绝，后续 QueryType 再次 exit 0。用户确认 Finder 连接正常。单独的 Python `pairing.py --session` 仍返回 SSLCertVerificationError，未改证书配置。最终采集 2,172,120 B，设备保持 iOS，logger 保留。

- **Mac Finder 连接修复候选 R1**（基线 `057b2608`，源码 `0f10a516`）：481 的两处问题。Mac attach 早于本机 62078，mode 3 现等待本地监听再拉起 USB，20 s 超时照常开启 EP0 和 mux。Mac 更新器同时报未知 DeviceRegistrationClass、Board ID 0，原厂 20H392 D22AP ApBoardID=0x06，原厂 lockdownd 任务表可见 BoardId/kMGQBoardId，配对专用 ADT 增加 `/chosen/board-id=0x06`，该属性能否经 MobileGestalt 到 Finder 待实测。主机只读取旧配对记录，三张证书均为 RSA 2048 / SHA-1，并用保存的根公钥验证三张原始签名成功，证书链形态与 code 18 独立跟踪，未降低 TLS 校验。Mac 当前没有枚举手机。无设备操作。

  `SDKROOT="$(xcrun --sdk macosx --show-sdk-path)" python3 -I x9/usb/test_mux_engine.py` 1/1，`git diff --check` exit 0。下列构建 kernel/prelink/boot 均 exit 0。已移动镜像到 `x9/out/apfs-finder-connect-r1/boot.img` 17,805,312 B，预链接内核 71,430,144 B。沿用 481 私有 UDID（0600）和 APFS extent 清单，未刷写。下一轮验收首插自动枚举、BoardId、无更新门控、Finder 信任和 TLS，证书接受仍待原厂会话或单独授权的 SHA-256 配对验证。

  ```sh
  env X9_HOMEBREW=/opt/homebrew /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I \
    x9/build/scripts/build-usb-prelink.py apfs-finder-connect-r1 --apfs \
    --root-manifest .local/x9/apfs/provision-20261128/full-system-r1-adopt/root-manifest.json \
    --boot-config x9/out/finder-connect-input/boot-device.json \
    --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1 --boot-arg x9_usb=3
  ```

- **481 / Mac 配对候选上机**（`aecc9f1b`）：经授权，从 480 唯一 Apple USB 设备进入 bootloader。主机 helper 新增 `--apple-mux`，先通过只读 EP0 帧确认 X9 再发命令。`python3 -u x9/tools/ios-reboot-bootloader-usb --apple-mux` 收到回执且检测到 fastboot，exit 0。封存 480（3,179,943 B），独立确认唯一 bootloader、b 槽及 64 MiB `boot_b`。启动 `python3 -u x9/tools/usb-live/usb_log.py --apple-mux --quiet --output ~/481.txt`（会话 43078）。`fastboot -s "$fb_id" flash boot_b x9/out/apfs-usb-pairing-480-r1/boot.img`（17,805,312 B）及 `fastboot -s "$fb_id" reboot` 均 exit 0。481 在 1.107 s 报 USB identity source=lockdownd length=40，4.547 s Apple USB 配置，10.109 s 连通回环 62078，10.159 s SpringBoard adapter active。Mac 最初列出 USB device-id 6；只读 QueryType exit 0，USB iSerial、lockdownd 实际值和私有构建输入三者相同。Finder 仍未显示手机，早期 Mac AMPDeviceDiscoveryAgent 的接入处理在 lockdownd 就绪前报 kAMDMuxConnectError。首次枚举期间主机无配对记录。用户拔插后，148.016 s 再配置，usbmuxd 分配 7；QueryType exit 0，随后读取到原生配对记录，`pairing.py --session --device-id 7` 到 StartSession TLS 后 exit 1。重试捕获 OpenSSL verify code 18（self-signed）；临时把记录的 DeviceCertificate 同时加入信任库后在设备 8 仍为 18，撤回临时改动，保留校验。用户报告 Mac 提示下载连接更新、随后安装失败。主机 MobileDeviceUpdater 记录 DeviceRegistrationClass 未知，Board ID 0 / ChipID 0x8015，并报没有匹配的推荐产品和 SUSoftwareUpdateErrorDomain 102。设备 GetValue 确认 iPhone10,3/D22AP/16.7.16/20H392/ChipID 0x8015；BoardId 和 DeviceRegistrationClass 查询被拒。原厂 20H392 BuildManifest 中 D22AP 的 ApBoardID=0x06、ApChipID=0x8015。板号差异是下一条调查线索，尚未证实它决定 Finder 更新门控。481 记录至 4,379,090 B，iOS 和 logger 保留。

- **480 / 酷安闪退**（f83be84d，只读）：rg 和 xcrun swift-demangle 均 exit 0。480 在 30.045–38.534 s 记录 9 次同型 dyld SIGABRT。CoolMarket 为 iOS 17.0 构建，要求 20H392 的 PhotosUI 未提供的 Swift 符号 _$s8PhotosUI30PHPickerViewControllerDelegateMp，即 PhotosUI.PHPickerViewControllerDelegate 的 protocol descriptor。安装已进入可执行文件加载阶段，该应用需兼容 iOS 16 的构建。未改系统框架或操作设备。

- **480 / 复位证据与实测配对标识**（`bda38617`）：经授权确认唯一 bootloader fastboot、b 槽，封存 479（2,331,932 B），启动唯一 `python3 -u x9/tools/usb-live/usb_log.py --apple-mux --quiet --output ~/480.txt`（会话 21538）。`fastboot -s "$fb_id" reboot` exit 0，沿用已刷 479，未刷写。TOPRGU `STA=0`、`NONRST=0`、`NONRST2=0x40002000` 与 479 开头一致，shim 的旧 console tail 输出处于禁用状态，本轮无可归因的旧 panic/pstore 尾部。480 采集到 1,253,499 B，USB 1.147 s 配置为 Apple mux，11.249 s 连通 62078，12.244 s SpringBoard adapter active。通过唯一 usbmuxd 连接读取原厂 `GetValue(UniqueDeviceID)` exit 0，验证 40 位十六进制并以 0600 保存在私有输入目录，实际标识不入 Git。

  配对专用 `x9/out/apfs-usb-pairing-480-r1/boot.img` 17,805,312 B。使用 `be841c90` 的已预链接内核与同一 APFS 清单，打包时从实测标识文件注入 ADT，仅开 `x9_usb=3`，CallProbe 使用默认关闭。以下命令 exit 0。镜像待实机验收，未发起 Pair，已启动的现有 iOS 保留。下次经授权刷入后先确认 USB iSerial 与 lockdownd UDID 一致，再验 Finder Trust 和 TLS。

  ```sh
  env X9_HOMEBREW=/opt/homebrew /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I \
    x9/build/build.py boot --kernel ../../x9/out/apfs-usb-lockdown-enum-r1-prelink/kernel.prelinked \
    --config x9/out/usb-pairing-480-input/local.json \
    --boot-config x9/out/usb-pairing-480-input/boot-device.json --name apfs-usb-pairing-480-r1 \
    --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1 --boot-arg x9_usb=3
  ```

- **479 / 通话音频和 Mac 配对实机**（`b08d08e1`）：经授权封存 478（2,774,265 B），用 `python3 -u x9/tools/ios-reboot-bootloader-usb` 收到回执并成功检测 fastboot，exit 0。独立确认唯一 bootloader、b 槽和 64 MiB `boot_b`。启动唯一 `python3 -u x9/tools/usb-live/usb_log.py --apple-mux --quiet --output ~/479.txt`（会话 14908）。`fastboot -s "$fb_id" flash boot_b x9/out/apfs-call-mac-pair-r1/boot.img`（17,805,312 B）和 `fastboot -s "$fb_id" reboot` 均 exit 0。479 在 1.109 s 启用 USB mux，1.117 s 为 480 Mbps，1.149 s 设置配置，APFS Data 与 SpringBoard 启动。Mac 枚举为 iPhone，`pairing.py --list` 为 1 台，`pairing.py --query-type --device-id 4` exit 0，设备 14.460 s 开通回环 62078。只读 GetValue 证实 USB 端标识长 9，lockdownd UniqueDeviceID 为不同的 40 位十六进制串。Mac 对短标识报配对记录路径错误，两个标识的 ReadPairRecord 均未取到记录。未发 Pair。双卡 50.136/50.143 s 获 IMS bearer ACK。用户确认 Finder 无 Trust 提示。用户报告 SIM2 一拨即卡，479 在 153.531 s 记录 InCallService 后中断（2,331,932 B）。末段无 VOICE20/CallList46/CALLPROBE 或 panic，通话未接通，未取得 PCM 证据。用户手动进 fastboot，主机只读确认唯一 bootloader、b 槽。未自动重启。

  **USB 标识修正**（`be841c90`）：mode 3 可由私有 `--usb-mux-udid-file` 将实测 40 位 lockdownd ID 放入 ADT `/chosen/x9-usb-lockdown-udid`，只改 USB iSerial。日志报告标识来源和长度。主机 `SDKROOT="$(xcrun --sdk macosx --show-sdk-path)" python3 -I x9/usb/test_platform_serial.py` 4/4 exit 0，`git diff --check` exit 0。下列命令用无 UDID 输入的枚举配置验证构建链，kernel/prelink/boot 均 exit 0，镜像 17,805,312 B，仅为构建验证。尚缺本机原始 UDID，未生成实机配对候选。经授权从当前 fastboot 重启现有 479 镜像后，先采 prior reset/pstore 与实测 UDID（私有 0600 文件），再打包配对候选。下一次拨号前先确认日志链畅通。

  ```sh
  env X9_HOMEBREW=/opt/homebrew /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I \
    x9/build/scripts/build-usb-prelink.py apfs-usb-lockdown-enum-r1 --apfs \
    --root-manifest .local/x9/apfs/provision-20261128/full-system-r1-adopt/root-manifest.json \
    --boot-config x9/out/call-mac-pair-input/boot-device.json \
    --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1 --boot-arg x9_usb=3
  ```


- **通话音频 / Mac 配对诊断候选**（基线 `99e4952e`，主机采集改动 `a73bcecb`）：478 日志选择器核对，14.018 s 媒体麦克风采得 48,224 帧，50.826/50.832 s 双卡 IMS data call accepted，未见通话 CallList/PCM 证据。Mac `python3 -I x9/usb/pairing.py --list` exit 0、0 台 native USB，`ioreg -p IOUSB -w0` 当时未枚举手机。478 boot-args 未启用 mode 3。已构建 `x9/out/apfs-call-mac-pair-r1/boot.img` 17,805,312 B，预链接内核 71,430,144 B。沿用 478 APFS 映射、内嵌安装器与 v6 runtime，启用 `x9_usb=3 x9_call_probe=1`，省略已由板级默认提供的 `x9_wifi_power=6 x9pl=1`，boot-args 594/607 B。内核、预链接、打包全 exit 0。刷写、重启、配对均未执行。

  ```sh
  env X9_HOMEBREW=/opt/homebrew /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I \
    x9/build/scripts/build-usb-prelink.py apfs-call-mac-pair-r1 --apfs \
    --root-manifest .local/x9/apfs/provision-20261128/full-system-r1-adopt/root-manifest.json \
    --boot-config x9/out/call-mac-pair-input/boot-device.json \
    --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1 --boot-arg x9_usb=3 --boot-arg x9_call_probe=1
  ```

  主机 `PYTHONPATH=x9/tools/usb-live python3 -m unittest discover -s x9/tools/usb-live -p test_usb_log.py -q` 2/2，`SDKROOT="$(xcrun --sdk macosx --show-sdk-path)" python3 -I x9/usb/test_mux_engine.py` 与同 SDK 下 `python3 -I x9/baseband/test_call_probe.py` 各 1/1，均 exit 0。下轮先用 `usb_log.py --apple-mux --quiet --output ~/479.txt` 保留 shim 与 Apple USB 日志，再依次确认 Mac 枚举、usbmux 握手、lockdownd QueryType。真实配对以 Trust 和 TLS 会话验收。通话先核对接通状态，再看 CCCI ch4、USIP 与双向听感。探针只读，语音 PCM provider 尚未接通。

- **478 / 安装器 R2 实机**（`cfb7d551`）：经授权，ADB 唯一 PLJ110、`_b` 且启动完成。执行 `adb -d reboot bootloader`，核对唯一 fastboot、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`。启动唯一 `python3 -u x9/tools/usb-live/usb_log.py --quiet --output ~/478.txt`（会话 70738），随后 `fastboot -s "$fb_id" flash boot_b x9/out/apfs-installer-477-r2/boot.img`（17,805,312 B）及 `fastboot -s "$fb_id" reboot`，三条设备命令均 exit 0。478 在 7.893 s 内嵌安装器 6 文件发布成功，8.498 s APFS Data 挂载，10.667 s SpringBoard adapter active，18.982 s 启动检查发现安装器已注册。USB 采集间歇超时，验收时日志 1,749,599 B，采集进程保留。57.764/57.820 s 分别为 installd 和 Helper 追加 AppSync 环境，83.366 s 记录拼多多进程，83.429 s 创建 IOSurface。用户确认通过 X9 安装器重试 477 的同一个 IPA，安装及启动成功。设备保持 iOS。

- **477 / X9 安装器（2026-11-28）**：基线 `af78ab86`，USB 8.009 s 内嵌安装器 6 文件写入，27.222 s 注册成功。用 474 UUIDText/DSC 解码 `.local/x9/apfs/logs-477/a.logarchive`，22:58:38.614、22:58:53.267 两个本地 IPA 请求均在 `MIClientConnection` 第 498 行拒绝，`lsd` 回报 `MIInstallerErrorDomain(25)`，缺 `CFBundleIdentifier`。22:58:16.452 的 StreamingUnzipService 写入 EFAULT 属独立下载事务。修复让 1.1 从 IPA 副本读取主应用 plist 并传入标识。APFS PID 1 先写入并校验完整签名包，再原子发布，更新时保留旧包。主机使用 macOS clang + libarchive 测试真实解析函数，11/11。设备未操作，下一轮待验旧包升级、同一 IPA 安装与启动。见 [AppSync README](x9/appsync/README.md#x9-安装器全-apfs-根)。

  修复源码 `1790ad3c`。工作树中下列构建命令均 exit 0，产物已迁回主工作树的 `x9/out/`。`apfs-installer-477-r2/boot.img` 17,805,312 B，预链接内核 71,430,144 B，签名安装器可执行文件 122,016 B，内嵌 6 文件共 126,791 B。首次 R1 内核编译因缺 `<sys/stdio.h>` 的 rename 标志失败，R2 已修复。沿用 477 的 APFS extent manifest、启动参数和已装 v6 runtime，设备无需为此候选另备 mailbox。没有推送或设备写入。

  ```sh
  python3 -I x9/appsync/build.py --out x9/out/installer-477-runtime-v2
  python3 -I x9/build/scripts/gen-installer-app.py x9/out/installer-477-runtime-v2/root/Applications/X9Installer.app
  env X9_HOMEBREW=/opt/homebrew /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I \
    x9/build/scripts/build-usb-prelink.py apfs-installer-477-r2 --apfs \
    --root-manifest .local/x9/apfs/provision-20261128/full-system-r1-adopt/root-manifest.json \
    --boot-config x9/out/installer-477-evidence/boot-device.json --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1
  ```


- **2026-11-28 全 APFS 根候选 `apfs-ims-bt-r1`（未刷写）**：`x9/out/apfs-ims-bt-r1/boot.img` 17,764,352 B（sha256 前缀 `9efd2aee`），`main` `0a6293b6` 加 BT payload 重生成。`rd=x9apfs x9_apfs=1 x9_bt_root=1`，boot-uuid = System `236033E5-…`，ADT 4,048 个 APFS extents 与私有清单 `.local/x9/apfs/provision-20261128/full-system-r1-adopt/root-manifest.json` 逐项一致。三项内容：
  - **APFS 容器改为设备侧写入**（`x9/tools/apfs_device_install.sh` + `apfs_userdata.py adopt`）：旧 `iosapfs-container-1.img`（B7）与写到一半的 `iosapfs-system-data-1.img` 已删除；新 16 GiB pinned+immutable 文件经 gzip 单次 push（7.58 GB，244 s）后在设备本地 `pinfile rawwrite`（201 s）写入，写入流、`rawhash` 读回、`adopt` 二次读回三处 sha256 均为 `88e99126…`，写后预检通过。**旧 B4–B7 与 `apfs-full-root-code-r1` 等映射旧容器的启动镜像禁止再刷**；纯 HFSX 无 `x9_apfs` 的镜像不受影响。`provision-20261128/full-system-r1` 状态目录作废。
  - **IMS ACT 时序修复**（`x9_factory_act_wait`，默认开）：460 磁盘日志显示 stage-4 IMS ACT 在 23.78 s 发出，早于 CommCenter DMS ONLINE（27.77 s EFUN=3），042f voice RAT 仍为 0；MD 6 ms 内拒绝（`0x150102`）后 fx 整轮 held，无 IMS PDN/注册，对应 MT 不振铃、IMS 短信不入站。现改为等该卡 042f 非零再发 ACT（120 s 上限后照发），ACT CNF 被拒时 15 s 间隔重试 4 次。`=0` 恢复旧行为。属推断修复，待实机看 `X9 FACTORY: SIMn in service … IMS ACT follows` 与 `IMS data call accepted`。
  - **蓝牙**：新 APFS System 卷由不含 X9 BT 文件的 clone 复制，jobs/Settings/bluetoothd/BlueTool 均为 Apple 原件，若不处理则 APFS 根下 bluetoothd 无 H4 桥。候选以 System 卷自身的 `launchd.plist`（`560df799`，含 metal 改动）为派生输入重建 10 文件 payload（含 11-27 的 teardown guard、Settings/BTAudio 诊断 dylib，默认不启用），首启由 PID1 安装，回执为 `X9 BT ROOT:`。另确认 HFSX 根上已装的 H4 dylib 早于 guard（460 无 `teardown … installed`），11-25 的旧 `x9_bt_root.inc` 备份在 `x9/out/apfs-bt-r1/`。
  - 主机：基带 64/64；通话桥 86/86（顺带修复 main 上已编译失败的 host harness 与 22b14768 后过期的 SIM1 断言）。分支核对：只剩 `main`，`.local/archive/worktree-wip-20261128/` 八个补丁的实质内容均已以改写形式在 main 中。

- 全 APFS R1 正在写设备。确认唯一 bootloader、b 槽与 64 MiB `boot_b`，封存 460（7,088,364 B）。`fastboot flash boot_b /Users/tosasitill/boot.img`、`fastboot reboot` 均 exit 0。首次等待超时后独立只读确认唯一 ADB、PLJ110/_b/boot_completed=1，`/data` 可用 271,746,692 KiB。已用 B7 状态所指的原始根清单执行 `python3 -u -I x9/tools/apfs_userdata.py provision --root-manifest "$root_manifest" --state-dir .local/x9/apfs/provision-20261128/full-system-r1 --image x9/out/apfs-full-system-r1/container.img --yes`（会话 13878）。新 16 GiB pinned 文件已通过预检和重叠检查，正在逐块写入。完成后以真实清单打包 `rd=x9apfs` 候选。全 APFS 启动刷写尚未授权。

- 全 APFS 根 R1 离线就绪（`b284ac2c` 加工作区改动）。`apfs_userdata.py image --data-role --size-mib 16384 --out x9/out/apfs-full-system-r1/container.img` exit 0。Data 复用 B7 种子、跳过 Setup 与迁移。初次 seed 因 macOS 返回合成盘在前而找不到物理盘，修为匹配 attach plist 与 APFS PhysicalStores 后成功。System 用只读的本地 16 GiB HFSX clone 复制系统与 Cryptexes，排除旧 `/private/var`，再用原厂 var 补 PID 1 挂载前需要的目录。两次 `seed-system --source x9/out/apfs-full-system-r1-source` 分别复制 System 和补 `--bootstrap-var /private/tmp/x9os/private/var`，exit 0。容器 17,179,869,184 B，System xid 379，Data xid 12，48,538 个 256 KiB 镜像块（12,723,945,472 B）。未迁移旧 App。
- `rd=x9apfs` 通过原有 UFS 传输发布 APFS，按 manifest 的 System UUID 选根。主机预检、6 项 APFS 测试及 `git diff --check` 通过。`/Library/Frameworks/Python.framework/Versions/3.13/bin/python3 -I x9/build/scripts/build-usb-prelink.py apfs-full-root-code-r1 --apfs --root-manifest .local/x9/apfs/provision-20261128/rewrite-b7/root-manifest-rewrite.json --boot-arg x9_apfs=1`（LLVM/lld 22）内核、预链接、打包均 exit 0，`x9/out/apfs-full-root-code-r1/boot.img` 17,711,104 B 是 HFSX 启动配置的构建验证。设备无操作。全 APFS 设备候选需另获授权后恢复 Android，预检至少 20 GiB 可用空间，分配并写入新的 pinned 容器 `iosapfs-system-data-1.img`，读回生成真实 extent 清单，再用该清单和预链接内核打包，替换 `rd=ufsroot0` 为 `rd=x9apfs`。旧 HFSX 与 B7 容器保留作回退。System 根挂载、Data 挂载与 launchd 均待实机验收。

- 460 用户确认已进入系统。APFS 8 GiB 窗口为读写，启动读取 checkpoint xid 13，`disk1s2` 挂载 `/private/var` 返回 0。CommCenter 成功以创建和读写标志打开 SQLite journal/WAL/SHM，SpringBoard 的本地存储助手 exit 0。日志至 234.809 s 未见 APFS 块 I/O 故障或 panic。根 `/` 为 HFSX。Data 为未加密独立卷，APFS 拒绝内容保护类文件，AKS 和默认会话错误仍在。基础挂载与运行时读写通过，写入跨重启持久性待验。

- B7 / 460 实机：按授权以 `fastboot flash boot_b /Users/tosasitill/boot.img`（67,108,864 B）和 `fastboot reboot` 恢复 Android，确认唯一 ADB 设备 PLJ110/_b/boot_completed=1。执行 `python3 -I x9/tools/apfs_userdata.py rewrite --state-dir .local/x9/apfs/provision-20261128/rewrite-b7 --image x9/out/apfs-b7-20261128/container.img --yes` exit 0，1,272 个块及写后预检通过。B7 与 B4 清单仅内容摘要变化。封存 459（3,697,840 B），`adb reboot bootloader` exit 0，确认唯一 bootloader b 槽与 64 MiB boot_b，启动 `python3 -u x9/tools/usb-live/usb_log.py --quiet --output ~/460.txt`（会话 57381），刷 B4（17,711,104 B）及重启均 exit 0。460 在 10.326 s 挂载 APFS Data，13.715 s SpringBoard AppSync 启动，88.177 s 有 mobileactivationd 调用，90.600 s SpringBoard 子进程返回成功，91–95 s 连续 present。采到 95.849 s（1,673,026 B）未见 datamigrator，默认会话仍报 19。USB logger 保持运行，Setup 与激活界面状态待屏幕确认。

- 459 用户确认已越过 logo 并进入激活界面，要求沿用 HFS 的 Setup 偏好。B7 离线候选在 B6 基础上加入三份 Setup plist，迁移和 Setup 的四份 plist 与 HFS 源码键值一致，权限 0600、501:501。原 APFS 测试 6/6，`git diff --check` exit 0。复用 B6 image 和 seed 命令，输出改 `x9/out/apfs-b7-20261128/container.img` 并追加 `--skip-setup`，均 exit 0。镜像 8,589,934,592 B，Data xid 13，9,645 个目录项，1,272 个镜像块。B7 未写设备，Setup 是否跳过待实测。激活状态由系统判断。

- B6 / 459（基线 `b284ac2c` 加本地变更）在 APFS Data 种子内写入与 HFS 同义的 20H392 迁移完成偏好，501:501、0600。主机 `PYTHONPATH=x9/tools python3 -m unittest discover -s x9/tools -p test_apfs_userdata.py -q` 6/6，`git diff --check` exit 0。复用 B5 的 image 和 seed 命令，输出改为 `x9/out/apfs-b6-20261128/container.img`，seed 增加 `--skip-migration`，均 exit 0，容器 8,589,934,592 B。按授权以 `fastboot flash boot_b /Users/tosasitill/boot.img` 和 `fastboot reboot` 恢复 Android，PLJ110/_b/boot_completed=1。执行 `python3 -I x9/tools/apfs_userdata.py rewrite --state-dir .local/x9/apfs/provision-20261128/rewrite-b6 --image x9/out/apfs-b6-20261128/container.img --yes` exit 0，1,272 个块及写后预检通过。核对 B4 与 B6 清单仅内容摘要不同。经明确授权再次 `adb reboot bootloader`，确认唯一 bootloader b 槽和 64 MiB boot_b，封存 458（2,376,388 B），启动 `python3 -u x9/tools/usb-live/usb_log.py --quiet --output ~/459.txt`（会话 2063），刷 B4 启动镜像（17,711,104 B）并重启，三条设备命令均 exit 0。459 在 9.553 s 挂载 APFS Data，12.394 s SpringBoard AppSync 启用，20.883 s 有显示 present，39.728 s 内未见 458 在 11.275 s 出现的 datamigrator 记录。AKS sel125/120 与默认会话挂载仍失败。USB logger 持续采集，进度条是否消失和桌面可操作性需屏幕确认。

- 458 用户屏幕报告显示进度条。日志 2.629 s 写入 migration preference，6.806 s 写入 Setup preference，均早于 7.512 s APFS 覆盖 `/private/var`。11.275 s 有 `com.apple.datamigrator` 运行证据，AKS sel93/34 返回 `0xe00002c7`。85 s 后仍有显示交换及 GPU 日志。推断进度条与首次迁移有关，尚无进度值或迁移完成证据。

- 458 实机用 `apfs-b4-20261128/boot.img`（17,711,104 B）搭配已写入的 B5 Data 卷。B4 与 B5 私有根清单仅 APFS 内容 SHA-256 不同，容器映射一致。封存 `~/457.txt` 1,726,766 B，经 `adb reboot bootloader` exit 0，确认唯一 bootloader、b 槽和 64 MiB `boot_b`。启动 `python3 -u x9/tools/usb-live/usb_log.py --quiet --output ~/458.txt`（会话 67854），`fastboot flash boot_b x9/out/apfs-b4-20261128/boot.img` 及 `fastboot reboot` 均 exit 0。7.512 s `disk1s2` 挂载到 `/private/var`，前轮 keybag 临时文件写入 ENOENT 未复现。8.353 s SpringBoard 通过 AppSync 运行文件校验，10.242 s FrontBoard adapter 启用。20.877 至 28.889 s 显示软件计数器连续有 present，屏幕视觉验收待确认。AKS sel125/120 仍为 `0xe00002c7`，usermanagerd 默认会话挂载仍报 19，状态栏桥因已有 AppSync 注入链跳过。logger 保持运行。

- B5 已写入设备。按授权执行 `fastboot flash boot_b /Users/tosasitill/boot.img`（67,108,864 B）及 `fastboot reboot`，均 exit 0。确认唯一 ADB 设备 `PLJ110`、`_b`、`sys.boot_completed=1`。执行 `python3 -I x9/tools/apfs_userdata.py rewrite --state-dir .local/x9/apfs/provision-20261128/rewrite-b5 --image x9/out/apfs-b5-20261128/container.img --yes`，exit 0。写前及写后预检、逐块核对、原 HFSX 根盘头和既有文件映射复核通过。8 GiB APFS 容器共 2,623 个 extents，核对 1,272 个镜像块。新清单与审计在 `rewrite-b5` 私有状态目录，保留上一版清单。设备停在 Android，iOS 桌面和 AKS 待实机验收。

- APFS B5 离线修复以 `b284ac2c` 加工作区改动为基线。Data seed 创建 root:wheel、0700 的 `keybags` 目录，并从匹配的构建清单纳入 AppSync 和状态栏桥运行文件。由原厂服务生成密钥包。主机预检 exit 0，`PYTHONPATH=x9/tools python3 -m unittest discover -s x9/tools -p test_apfs_userdata.py -q` 6/6 exit 0，实际清单校验通过 11 个文件、3,445,359 B。`python3 -I x9/tools/apfs_userdata.py image --data-role --out x9/out/apfs-b5-20261128/container.img` exit 0，生成独立 8,589,934,592 B 容器。下列 seed 命令经交互认证执行，exit 0，Data xid 12，共 9,641 个目录项和 11 个新增运行文件。报告记录 1,272 个写入块，共 333,447,168 B。离线镜像就绪，设备尚未写入。下一次须明确授权后，经 Android adb root 预检，使用现有 provisioning 状态执行 `apfs_userdata.py rewrite`。桌面和 AKS 行为待上机验收。

  ```sh
  sudo "$(command -v python3)" -I x9/tools/apfs_userdata.py seed \
    x9/out/apfs-b5-20261128/container.img --source /private/tmp/x9os/private/var \
    --appsync-runtime .local/x9/appsync/runtime-20261112-v6/runtime.json \
    --display-build x9/out/apfs-b2-20261128-kernel/display/display-build.json
  ```

- 457 实机：`apfs-b4-20261128` 刷写 `boot_b` 和重启均 exit 0，唯一 USB logger 采集 `~/457.txt`。7.300 s `/dev/disk1s2` 已挂载到 `/private/var`，`insecure_boot_enabled` 生效。用户报告未进入系统，日志持续至 177 s 以上。新 Data 卷缺少 `/private/var/keybags` 和 AppSync/UI 运行文件，usermanagerd 写 keybag 报 ENOENT、AKS sel125/120 返回 `0xe00002c7`，SpringBoard 桥因运行文件缺失未修改。缺失文件与界面失败的完整因果仍待验证。下步离线检查 seed 和启动初始化时序，设备操作须另获明确授权。
- 续查确认 `sweet_x9_prepare_keybags` 及 UI 安装在 PID 1 执行前运行（457 的 2.574 s），APFS 在 mount-phase-2（7.300 s）覆盖 `/private/var`，早期写入位于 HFS 的文件因此不可见。现有 seed 仅复制原厂 OS.dmg 的 var，不包含 X9 私有运行文件。需设计挂载后初始化及运行文件迁移，并核对 AKS 错误；当前尚无可验证的修复候选，未执行设备写入。

- 2026-11-28 清理：分支全部合入或淘汰，只剩 `main`；worktree 已全部移除，产物移至 `x9/out/retained-worktree-artifacts-20261128/<名>/`，未提交补丁存于 `.local/archive/worktree-wip-20261128/`。
- 下表首个通话／短信候选已上机，见 `~/445.txt`。刷写前确认 Android `PLJ110`、`_b`、`sys.boot_completed=1`，`adb reboot bootloader` exit 0。核对唯一设备、bootloader b 槽、64 MiB `boot_b` 后启动唯一 USB logger（会话 57101），`fastboot flash boot_b` 和 `fastboot reboot` 均 exit 0。
- `445.txt` 确认 SpringBoard 启动，6.575 s MobileGestalt epoch marker 写入成功，25.969/25.971 s 双卡 IMS 快照均为 0，26.017/26.022 s 双卡 `4904` 诊断订阅确认。用户确认蓝牙可搜到设备，配对、重连和音频未测。
- 用户报告拨号时卡死。`445.txt` 在 48.518 s 触摸抬起处截断，1,605,591 B。采集器随后报 libusb -99 并断开，保留会话。末段未见 `VOICE20`、`0901` 或 panic。只读确认设备现为唯一 bootloader fastboot，`is-userspace: no`、`current-slot: b`。未发送新重启或刷写命令。下一次授权启动时先采 prior reset/pstore，再定位拨号入口。
- 用户授权同镜像复测。封存 `445.txt`，旧 logger exit 0。重新确认唯一 bootloader b 槽后启动 `~/446.txt` 新 logger（会话 10004），`fastboot reboot` exit 0，本次未刷写。
- `446.txt` 已捕获 SpringBoard、双卡 IMS 快照 0 和 `4904` 订阅成功。先前复位的 TOPRGU `STA=0`、`NONRST=0`、`NONRST2=0x40002000` 与 445 开头一致，未取得能归因的旧 panic 或 pstore 内容。69.764 s SIM2 发出 `0901`，基带确认成功并报 ECPI130。75.929 s 收到挂断操作后发出 `0905`，75.936 s ECPI133/16，CallList 发布 END。该窗口未见振铃或接通，之后日志持续至 561.514 s。
- 用户要求停到 fastboot。主机最初未枚举到设备，`python3 -u x9/tools/ios-reboot-bootloader-usb` 等待 60 s 后 exit 1，未发出重启请求。用户随后手动进入 fastboot，主机确认唯一设备、`is-userspace: no`、`current-slot: b`。封存 `446.txt`（3,964,400 B），未检测到运行中的 USB logger。
- Terra 离线复核 `446.txt`。SIM2 IMS 快照早于拨号约 47 秒（9427、20666），挂断前约 6 秒内无振铃，旧 441 的自然失败 `2172` 需另行对照。SIM1 短信在 86.425 s 得 `0606/0x21014b`，两个独立的 44 B 重试返回 `0x5e`，未见后续基带发送（22767 起）。SIM2 三次 `0606=0` 均有主机入队收执且未请求状态报告，投递仍待对端证实（19763、23566、34226）。双卡 `0608=0x210000` 无法区分 CPMS 与 CMGL 失败（17674 起）。后续分别补拨号窗口 IMS 状态、重试 TLV 形状和同卡 CPMS/CMGR 诊断。未改代码或操作设备。
- 本轮刷入拨号窗口 IMS／短信诊断候选。核对唯一 bootloader fastboot、b 槽和 64 MiB `boot_b` 后启动 `~/447.txt` 单一 USB logger（会话 30969），`fastboot flash boot_b`、`fastboot reboot` 均 exit 0。日志已到 SpringBoard、双卡 IMS 快照 0、双卡短信 host-ready。双卡 CPMS 均返回可解析响应，CMGR index 1 均返回 `0x210000`。logger 保持运行，待拨号和实际收发复测。
- 用户报告双卡拨号和短信均失败。`447.txt` 仅见一笔 VOICE20，归属 SIM2。69.420 s ECPI130 与同卡 IMS 原始状态 0，约 32.6 s 无振铃或接通，102.018 s 发送挂断 `0905` 后回 `133/16`。SIM1 本轮未见 VOICE20 到桥，源码仍仅准入已验证的 SIM2 拨号路径。SIM1 短信首发回 `0x21014b`，两次重试均带 `0x14/1B` 和 `0x15/4B`，桥回 `0x5e`，字段值和重发语义待核。SIM2 三次短信均获基带受理且未请求状态报告，当前日志无投递证明。
- rev 284 Metal/PanVK mailbox 已写入并逐段读回确认，共 53,411,840 B。iOS 安装与 GPU 性能尚未验收。
- 2026-11-28 刷入 `apfs-b2-20261128`（`main` `b284ac2c`，`x9/out/apfs-b2-20261128/boot.img` 17,711,104 B）。停用旧 `454` logger 后核对唯一 fastboot 设备 `3B15A200HFQ00000`、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`，启动唯一 `usb_log.py`（会话 95067）采集 `~/455.txt`，`fastboot flash boot_b` 与 `fastboot reboot` 均 exit 0。实机已进 `SpringBoard`（18.609 s）并持续至 46 s+；`mount` 已识别 `boot container: /dev/disk1, data volume: /dev/disk1s2 env: 0`（8.377/8.579 s），但紧随其后报 `get_ioreg_entry_property:11063: failed to get ioreg entry property max_fs_entries for: fstab`，未见 `type=apfs` 挂载，`usermanagerd` 仍报 AKS `0xe00002c7` 与 `Failed to update userdata volume device (disk1)`。
- 离线定位 `455.txt` fstab 断点并构建 `apfs-b3-20261128`（未刷写）。反汇编 `libsystem_info.dylib` 与 `apfs.kext` `DT_get_fstab_entries` 确认 `/sbin/mount -P` 经 `getfsent()` 查询 `sysctl vfs.generic.apfs.edt_fstab`，该接口读取 `IODeviceTree:/filesystems/fstab` 的 `max_fs_entries`（u32）及子节点的 `vol.fs_file`、`vol.fs_type`、`vol.fs_mntopts`、`vol.fs_passno`（u32）和 `vol.fs_role`（u16）。已更新 `x9/tools/ufs_root_manifest.py` 补全 `max_fs_entries=1` 与 `/private/var` Data 卷条目（`vol.fs_passno=2`、`vol.fs_role=0x40`），复用 `apfs-b2-20261128-prelink/kernel.prelinked` 生成 `x9/out/apfs-b3-20261128/boot.img`（17,711,104 B），待授权回 bootloader 刷写并开 `~/456.txt` 验证。
- 2026-11-28 刷入 `apfs-b3-20261128`（17,711,104 B）并开 `~/456.txt`（271,009 B）。`mount` 已通过 `DT_get_fstab_entries` 并将 `/dev/disk1s2` 送入 `apfs` 挂载，随后屏显 panic：`panic(cpu 2 caller 0xfffffe000baff4c0): "unencrypted data volume is not allowed" @apfs_vfsops.c:2674`。反汇编确认 `insecure_boot_enabled` 读取 `IODeviceTree:/filesystems` 下的 `DoNotUseSEP` 属性以放行未加密 Data 卷。已在 `x9/tools/ufs_root_manifest.py` 补 `DoNotUseSEP=1` 并构建 `x9/out/apfs-b4-20261128/boot.img`（17,711,104 B），待回 fastboot 授权刷写并以 `~/457.txt` 验证。

| 离线候选 | 镜像与边界 |
| --- | --- |
| 通话 / 短信流程更新 | `x9/out/retained-worktree-artifacts-20261128/main-call-integration/x9-call-sms-flow-20261127-r1/boot.img`，15,400,960 B，基线 `bb5c8557` 加本工作树补丁，启用 `x9_call_sip_diag=1` |
| IMS 配置缓存 raw 解码 | `x9/out/retained-worktree-artifacts-20261128/main-call-integration/x9-radio-feature-decode-20261127-r1/boot.img`，15,388,672 B，内核 31,997,672 B，基线 `bb5c8557` 加工作树补丁。启用 `x9_call_sip_diag=1 x9_sms_diag=1 x9_sms_srr=1`，未刷写 |
| 拨号窗口 IMS / 短信诊断 | `x9/out/retained-worktree-artifacts-20261128/main-call-integration/x9-radio-dial-sms-diag-20261127-r1/boot.img`，15,405,056 B，内核 31,997,464 B，基线 `bb5c8557` 加工作树补丁。启用 `x9_call_sip_diag=1 x9_sms_diag=1`，本轮刷入 |
| 双卡 SMS 状态报告请求 | `x9/out/retained-worktree-artifacts-20261128/main-call-integration/x9-radio-sms-srr-20261127-r1/boot.img`，15,405,056 B，内核 31,997,464 B，基线 `bb5c8557` 加工作树补丁。启用 `x9_call_sip_diag=1 x9_sms_diag=1 x9_sms_srr=1`，本轮刷入 |
| 通话 IMS / SIM2 失败诊断 | `x9/out/retained-worktree-artifacts-20261128/main-call-integration/x9-call-ims-failure-20261127-r1/boot.img`，15,400,960 B，源码 `95f18613`，标准设备配置 |
| 蓝牙能力缓存 | `x9/out/x9-bt-mgwipe-20261126-r2/boot.img`，15,417,344 B，复用 444 已装诊断 dylib，`x9_bt_root=0 x9_bt_settings_diag=1` |
| rev 284 无线诊断 | `x9/out/x9-radio-284-diag-20261126/boot.img`，15,417,344 B，`x9_bt_root=1 x9_bt_settings_diag=1 x9_sms_diag=1` |
| rev 284 mailbox 包 | `x9/out/x9-metal2vk-mailbox284-20261126/`，保留 stage 日志及匹配包 |

拨号窗口 IMS／短信诊断候选用于 447，双卡短信状态报告请求候选用于 448。IMS 配置缓存 raw 解码候选未刷写。`build.log` 与各镜像同目录。首个候选使用 LLVM 22、MacOSX 14 SDK 执行 `python3 -I x9/build/build.py all --boot-config x9/build/boot-device.json --boot-arg x9_call_sip_diag=1 --name x9-call-sms-flow-20261127-r1`，exit 0，内核 31,997,160 B。MacOSX 14 SDK 下 `python3 -I -m unittest discover -s x9/baseband -p 'test_*.py' -q` 24/24，`python3 -I x9/tools/test_x9_call_bridge.py` 使用 Homebrew clang++ 与该 SDK，ASan/UBSan 85/85，均 exit 0。通话 C++ 全集基线另有四个失败用例，未计入此套件，详见旧 §6.66 和 §6.75。


- 调度优化（feat/sched-opt，离线完成，未上机）：诊断确认卡/烫主因是 ADT 单簇扁平化（MAX_CPU_CLUSTERS=1，调度器无三档核心感知）、governor v1 比例爬升慢且 util 非频率不变、热 cap 85°C 才收敛、8 核无下线/深度空闲。已落地策略 v2（纯头 `x9_sched_policy.h` + glue，boot arg `x9sched` 默认 0=逐字旧行为）：bit1 场景化 CPU 决策（峰值衰减 util、场景目标/下限、70–95°C 平滑热 cap、几何降频），bit2 场景推荐核掩码，bit4 LOAD/CAMERA 场景 GPU 目标 70%。主机测试 99 断言 + 基带 39/39，整树候选 `x9/out/sched-opt-20261127/boot.img`（15,659,008 B）构建通过。诊断、OPPO 对照表与上机 A/B 清单见 `x9/sched/README.md`；相机场景提示 `sweet_x9_sched_camera_active()` 已留接口、未接相机文件（避与并行相机工作冲突）。

- CPU 下线/深度空闲（feat/cpu-offline，离线完成，未上机）：补齐调度优化留下的结构性缺口。PSCI 证据钉死（DTS psci-1.0/smc、idle-states 原始参数 cpuoff=0x00010000 与 Linux cpu_psci_cpu_die 的 CPU_OFF 参数一致；原厂 core_ctl min_cpus={4,0,0}）。XNU 盘点找到三处阻断：`ml_cpu_can_exit` 在本构建（无 USE_APPLEARMSMP）恒 false、`SweetCPU::quiesceCPU/haltCPU` 是 panic 桩、startCPU/initCPU 不支持热重启/恢复；且 `cpu_exit_wait()` 在本配置是空操作，下线确认必须走 AFFINITY_INFO。实现（boot arg `x9cpuoff` 位掩码，默认 0=逐字旧行为）：bit1 设施（PSCI 探测 + quiesce/resume/restart 武装）、bit2 场景/负载排空策略（纯头 `x9_cpuoff_policy.h`，IDLE 10s/LIGHT 低负载 20s 排空大核，默认保留 cpu7 与一个大核在线，比原厂更保守；场景需求立即上线、防抖/退避/黑名单齐备）、bit4 超大核可下线、bit8 大核可排空、bit16 实验 CPU_SUSPEND 深度。安全线：cpu0 与小核簇永不下线（策略+quiesce 双层）、haltCPU 睡眠路径保持 panic 不动、下线失败回滚 online、上线失败 park 不 panic 且管理器拉黑。主机测试 63 断言 + 基带 42/42 + sched 套件 OK，整树候选 `x9/out/cpuoff-final-20261127/boot.img`（15,663,104 B）构建通过。证据、盘点与上机清单（探测→策略循环×20→待机 A/B→唤醒可靠性→suspend 深度探针）见 `x9/cpuoff/README.md`；待上机探测：ATF 对 suspended 核的 CPU_ON 语义、非 cpuidle 上下文 CPU_SUSPEND 接受度、suspended 核的 AFFINITY_INFO 值。

## 2. 环境与固定输入

### 2.1 工具

Xcode 15、MacOSX 14 SDK、KDK `KDK_13.5_22G74`、Homebrew LLVM/lld 22、ccache、Python 和 lz4。私有构建配置为 `x9/build/local.json`。编译器和 SDK 路径以本机配置为准。

### 2.2 构建与依赖文档

- [构建契约](x9/BUILD.md)与[外部依赖](x9/EXTERNAL-DEPENDENCIES.md)记录工具链、来源和布局。
- XNU 改动放在 `x9/xnu/` 补丁栈并通过 `x9/xnu/build-xnu.sh` 构建。overlay 改动放 `x9/kernel/src/`，新增对象同步 `recipe.json` 和 `link-order.txt`。
- 并行实验使用隔离工作树及独立输出目录。保留私有输入、分区备份和其他工作树的未提交改动。

### 2.3 `.local/` 固定布局

- `dxb/`、`dxb-iosabi/` 为 XNU 对象树，`apple/ios16-20H392/` 和 `apple/dsc-20H392/` 为 Apple 原始输入。
- `references/`、`vendor/` 保存固定上游参考与板级源文件。X9 固件、modem、运营商包、根盘与备份均在 `.local/x9/`。
- iOS 根盘为现有 `userdata` 内 pinned/immutable 的 32 GiB HFSX extents，由 `ufsroot0` 挂载。UUID、extent 和设备标识只从私有 manifest 读取。
- 构建只使用本仓库和固定工具链。完整输入列表以校验脚本为准。

```sh
python3 -I x9/build/prepare-local.py --check
```

## 3. 构建与设备

完整候选使用 `boot-device.json` 和从未用过的输出名。boot args 上限约 607 B。

```sh
PATH=/opt/homebrew/opt/llvm@22/bin:$PATH \
  python3 -I x9/build/build.py all \
  --boot-config x9/build/boot-device.json --name <unique-name>
```

单独编译使用 `build.py kernel`，仅打包用 `build.py boot --kernel <kernel>`。插件在 mailbox/root，当前内核 allowlist 为 284。插件 revision 或 hash 变化才需要匹配的重新 staging/安装。纯内核候选可以复用已 stage 的 284 包。

### 3.5 设备步骤

1. 每次刷写、重启和 root/mailbox 操作按 [AGENTS.md](AGENTS.md) 取得明确授权。设备只写 `boot_b`，不支持 `fastboot boot`。
2. iOS 回 bootloader 用 `python3 -u x9/tools/ios-reboot-bootloader-usb`。独立确认唯一 fastboot 设备、`is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`。任何条件不符即停。
3. 经授权启动 iOS，先用 `python3 -u x9/tools/usb-live/usb_log.py --output ~/NNN.txt` 开唯一 logger 并选新日志文件。刷写成功后再重启。保留本轮完整日志。
4. 恢复 Android 使用用户指定的 `/Users/tosasitill/boot.img`（67,108,864 B）。刷写成功后才重启。确认唯一 ADB 设备、`PLJ110`、`_b` 和 `sys.boot_completed=1`。
5. root/mailbox 当次执行 preflight 和私有 extent manifest 核对，禁止改其他分区、切槽或 live sysfs 探测。

## 4. 优先验证

- 448 WDS 离线复核（基线 `bb5c8557` 加现有集成补丁，报告提交 `1b13021f`）。完整事务有两笔 SIM1 默认数据 `0x20` 和两笔 `0x2d`，无可关联到 SIM2 IMS 的 WDS Start/runtime settings。`0x5566` 为蜂窝数据状态（8 次 `0x5e`），`0x5568` 为动态数据换卡许可（3 次 `0x5e`），`0x5569` 两次确认 SIM1 默认路由。Apple IMS runtime settings 读取 `0x23`/`0x2e` 代理地址及 `0x32` S-NSSAI，待定位同卡 MD 来源与 IMS context。文档中的 `llvm-objdump` / `awk` 复核命令 exit 0。`SDKROOT="$(xcrun --sdk macosx --show-sdk-path)" python3 -I -m unittest discover -s x9/baseband -p 'test_*.py' -q` 25/25 exit 0，`CXX="/opt/homebrew/opt/llvm@22/bin/clang++ -isysroot $(xcrun --sdk macosx --show-sdk-path)" python3 -I x9/tools/test_x9_call_bridge.py` 86/86 exit 0（MacOSX 14 SDK）。无桥行为改动、构建、CI、设备操作或 push。下一次取得授权后对齐实际 bundle、同卡 IMS context/P-CSCF 和 SIP REGISTER，再判断 SIM2 振铃故障。见 [WDS 复核](docs/network/2026-11-27_ims-wds-report.md)。

- VoNR／视频／WFC／IMS SMS 续查（离线；仅只读诊断）。原厂 SIM2 `radio-baseline.txt:1117–1266` 见 VoNR 和 LTE/NR 视频启用，WFC 与 Wi‑Fi 视频关闭；原厂拨号仍会振铃。ASC `MtkMmTelFeature.convertCapability` 对应 LTE/NR 语音 feature 0/6、LTE/NR 视频 1/7、IWLAN 语音/视频 2/3。20H392 `updateVoNRState` 已定位 NAS `010b`、tag1/u32、值由 enum==1 得出，447/448 未见该请求。`5562` 是 iOS Wi‑Fi 通话状态上报，448 有拒绝日志，不能代作 WFC 开关。原厂 IMS SMS 经 `MtkImsSmsImpl → ImsService → 按 phoneId 选 ImsRILAdapter → RIL 2133/sendImsSmsEx`，iOS 另有按 PersonalityID 创建的 SMS client。下一步闭合原厂 2133 的运行样本、MD 域选择与入站 IMS ACK，及 iOS 运行时 bundle 选择、IMS PDN 与 SIP REGISTER。定点 ASC 和 Apple 汇编保存在 `x9/out/ims-carrier-policy-20261127/`。设备保持 fastboot，未刷写。

- 本轮静态闭合 Apple 逐 PersonalityID 的 IMS 策略输入，并更正 CommCenter 路径：主程序在 `System/Library/Frameworks/CoreTelephony.framework/Support/CommCenter`（24,740,528 B，本地符号已剥离）。`VoLteControl::initialize` 绑定逐 `SimSlot` 的 `ims_voice_support`、`ims_preference_states`、`current_data_slot`、`operator_bundles`、`in_home_countries_definite`；`/cc/props/volte_and_vowifi_prov_state` 为 `map<PersonalityID, VolteAndVoWiFiProvisioningState>`，由 `sd::IMSSubscriberEventHandler::handleVolteAndVoWiFiProvStateChanged_sync` 的 `$_12`–`$_15` 转成 `BoolWithUnknown`，再进 `SystemDeterminationManager::handleVoLTE/VoNRFeatureSupportChanged_sync(PersonalityID, …)`；解析使用 `map<PersonalityID, shared_ptr<IMSSubscriberControllerInterface>>`，不含 SIM slot。模型 `updateVoLTEEnabled/updateVoNREnabled` 写各自 `DataCache+0x38/+0x39`，`evaluateImsFeature_sync` 依据注册状态重算并打印 `IMS Feature: VoLTE/VoNR feature is turned`，`evaluateIMSServiceMasks` 产生 cell/wifi 掩码。Carrier 事实：20H392 无 `46015` bundle（全 plist 无该串）；`46000` D22 override 设置 `Voice.EnableVolteByDefault=true` 与 SMS `allowCSFBInVolteMode=true`，省略 `EnableVoNRByDefault`。同一 override 提供 `IMS` APN（type-mask `131072`）、`SupportsImsCapability=true` 和 `AttachAPN`。`carrier.plist` 和 `Default.bundle` 的原始 plist 均无 IMSConfig。两卡的实际 bundle 与 provisioning 待实机确认。桥仍只准入 NAS `0x20/0x24/0x4d/0x4f/0x5556`，`0x10b`/`5562` 未证明映射，不放行；诊断仍为只读 `0a02`、拨号 `0a04`、可选 `4904`。主机基带 25/25、通话 86/86 exit 0（SDK 26.5）。详见 [iOS 输入链](docs/call-ios-bridge.md#apple-逐-personalityid-ims-策略静态输入链)。

- 本轮核对原厂 ASC `ImsConfigUtils`、`MtkImsConfigImpl`、`ImsConfigController`、`ImsRILAdapter`、`MtkMmTelFeature`，逐卡 RIL 2136 feature 批次和 2077 聚合入口已定位。固定 MD class 0 `0a02` 返回六字节同卡缓存，现有桥已接只读 `0a02/0a03` 和 `NAS33` 路由／意图诊断。有效运营商策略输入、逐 PersonalityID 绑定及 `0a00` 持久化/驻留副作用仍未闭合。候选 `x9/out/x9-radio-ims-feature-20261127-r1/boot.img` 15,405,056 B，内核 31,997,672 B，`bb5c8557` 加集成补丁；`python3 -I x9/build/build.py all --boot-config x9/out/x9-radio-sms-srr-20261127-r1.boot-device.json --boot-arg x9_call_sip_diag=1 --boot-arg x9_sms_diag=1 --boot-arg x9_sms_srr=1 --name x9-radio-ims-feature-20261127-r1` exit 0。基带主机回归 24/24，exit 0，覆盖逐卡隔离、错卡确认和超时。设备无操作，候选未刷。私有 ASC 输出和 MD 定点反汇编在 `x9/out/ims-carrier-policy-20261127/`。

- 本轮静态闭合原厂 2136 → native `0xcf18` → `0xcf11` → Rmm `0a00/tag102`，并更正严格映射：RIL 2136→`0xcf18`、2077→`0xcf10`，`0xcf11` 是 native 内部构造。`RtmImsController::onHandleRequest` 对 cf10/cf11 都先 `cacheimscfgparams` 再 `requestToMcl`；cf10 在 featureVersion≥2 且 status==1 时把前两个 int 的 `1` 改写为 `3`，cf11 不做。`RmmImsControlRequestHandler` 把两者同一路由到 `requestSetImsCfg`，最终发送 `0a00` TLV100=0、TLV102 六字节；`imstestmode`/`imsdisablesms` 只修正 byte4/5。六字节由逐卡 VoLTE/ViLTE/WFC/ViWiFi、全局 IMS SMS、VoNR/ViNR、dynamic switch 和 status/key1004 门控聚合；byte0/byte1 的 `3` 是语音/视频位组合，byte3=WFC&ViWiFi，byte5 非 Java eims 直接复制。2136 路径还会写回 `persist.vendor.mtk.volte/vilte/vonr/vinr.enable` 并调用 SIP UA；直接注入 `0a00` 不会复现这些副作用。未闭合项仍是 `0a00` 之后的持久化、驻留重注册和运营商门控运行时效果。2133 GSM 则经 AIDL/native 汇合到 MIPC `0605`，TLV104 仅属内部 `DEB9`；这证明 AP 传输汇合，不证明 IMS 域选择、承载或投递。共享 `4606/4607/4603/4609`、`8602/8604` 不可单独当作 IMS ACK。当前桥只把 `0a02/0a03` 六字节同时打印为 raw 与 VoLTE/VoNR/ViLTE/ViNR/WFC/ViWiFi/SMS/IMS 位，不新增 `0a00` writer。主机 `python3 -m unittest x9.baseband.test_ims_boot_snapshot -v` 在 Xcode 15/MacOSX14 SDK 下 2/2 exit 0（含 raw/位解码和超时/错卡）；完整 `python3 -I -m unittest discover -s x9/baseband -p 'test_*.py' -q` 25/25 exit 0。随后用 `x9-radio-feature-decode-20261127-r1` 新名称完成离线构建，exit 0，boot 15,388,672 B、内核 31,997,672 B；未刷写、未重启、未做设备验收。上文 r1 候选早于该日志解码，不能拿来宣称已观测 raw 值。详见 [2136/2133 汇合](docs/call-ios-bridge.md)。

- 原厂 SIM2 在 `0901` 前已 IMS 注册，拨号后 3.584 s 报 ECPI2，3.835 s 捕获 SIP 180。448 同卡两笔拨号后的 `0a05` 均返回状态 0，未见 ECPI2/132/6 或 SIP 诊断事件；435/441 的自然失败 2172 指向 MD 待处理 CC 服务拒绝。优先追真实 IMS feature/注册及承载。原厂 `0a00` 前后分别有注册与 MmTel Voice 证据，不能只补配置 ACK。离线分析未操作设备、未改桥接代码。见 [拨号对照](docs/call-ios-bridge.md#2026-11-27原厂振铃与-448-拨号窗口对照)。

- 本轮 `python3 -u x9/tools/ios-reboot-bootloader-usb` exit 0，独立确认唯一 bootloader fastboot、b 槽、64 MiB `boot_b`。旧 logger exit 0，保留 `447.txt` 4,312,589 B。启动 `~/448.txt` 单一 logger（会话 53540）后，刷写状态报告镜像及重启均 exit 0。
- `448.txt` 已见 SpringBoard，25.469/25.471 s 双卡 IMS 快照均为 0，25.513/33.993 s 分别确认 SIM1/SIM2 短信 host-ready。用户报告双卡通话、短信均失败。捕获两笔 `0901`（token 885、1316），均走 SIM2，`0902=0`、拨号时 IMS 原始状态 0、ECPI130 mode 0，未见振铃或接通。两笔分别在约 25 s 和 34.6 s 后由主机 `0905` 挂断，均回 ECPI133/16，未采到自然失败原因。当前源码仍固定 SIM2 拨出 profile。
- `448.txt` 四笔首发均请求 TP-SRR。`0606` 分别为 SIM2 token 658 `0x21087c`、SIM1 token 1167 `0x21014b`、SIM2 token 1168/1530 `0`（基带受理）。两次失败后的 RawSend 重试均带 `0x14/1B`、`0x15/4B`，在桥内拒绝。封存时仍未捕获 `8603`。
- 本轮 `python3 -u x9/tools/ios-reboot-bootloader-usb` exit 0，独立确认唯一 bootloader fastboot、b 槽。旧 logger 已停止，`448.txt` 封存为 3,685,384 B；设备停在 fastboot，本轮未刷写。
- `bb5c8557` 加集成工作树改动。双卡显式 GSM RawSend 重试要有 `0x14=1` 和 `0x15/u32`，后者须能装入一字节 TP-MR。按 AOSP 给私有 `0605` SMS-SUBMIT 副本设 TP-RD 与 TP-MR，保留 TP-SRR 和现有 owner；无自主重发。启用通话诊断时记录拨号拒绝前的已绑定 SIM 与错误。SIM1 原生拨号和 SIM2 IMS 域选择需要原厂同卡拨号及域配置证据。本地基带 24/24、通话 86/86，均 exit 0（MacOSX14.0 SDK、通话 CXX 指定 LLVM 22 和 `-isysroot`）。候选 `x9/out/x9-radio-sms-retry-20261127-r1/boot.img` 15,405,056 B，内核 31,997,464 B。`python3 -I x9/build/build.py all --boot-config x9/out/x9-radio-sms-srr-20261127-r1.boot-device.json --boot-arg x9_call_sip_diag=1 --boot-arg x9_sms_diag=1 --boot-arg x9_sms_srr=1 --name x9-radio-sms-retry-20261127-r1` exit 0。重试、投递和拨号均待实机验证。

- 依据 [AOSP GSM SMS-SUBMIT](https://raw.githubusercontent.com/aosp-mirror/platform_frameworks_base/android-15.0.0_r1/telephony/java/com/android/internal/telephony/gsm/SmsMessage.java) 补双卡诊断开关 `x9_sms_srr=1`。已准入的 GSM RawSend 在 `0605` 私有副本中设置 TP-SRR 位，保留 SIM 路由、事务和现有 `8603/8604` 路径。SIM1 首发已到基带，`0x21014b` 和重试语义待核。SIM1 拨号缺固定 Android 同卡样本，现有实测仅支持 SIM2 的 profile，未扩展准入。基带主机回归 24/24，`prepare-local.py --check` 通过。`build.py all --boot-config x9/out/x9-radio-sms-srr-20261127-r1.boot-device.json --boot-arg x9_call_sip_diag=1 --boot-arg x9_sms_diag=1 --boot-arg x9_sms_srr=1 --name x9-radio-sms-srr-20261127-r1` exit 0。配置省略板级默认 `x9pl=1`、`x9_wifi_power=6` 以满足 boot-args 上限。无设备操作。

- 新诊断候选在 SIM2 拨号准入后追加一次只读 `0a04`，日志用原拨号 token 对齐 `0a05` 原始状态。短信 `0x5e` 仅记录非 PDU TLV 类型和长度，诊断含现有只读 CPMS/CMGR。主机回归基带 24/24、通话 86/86，`prepare-local.py --check` 通过。执行 `python3 -I x9/build/build.py all --boot-config x9/out/x9-radio-dial-sms-diag-20261127-r1.boot-device.json --boot-arg x9_call_sip_diag=1 --boot-arg x9_sms_diag=1 --name x9-radio-dial-sms-diag-20261127-r1` exit 0。候选配置省略板级默认 `x9pl=1` 以满足 boot-args 上限。无设备操作。

- **蓝牙**：444 有 HCI 扩展扫描和 120 条广播，但 Settings 走 XPC invalid → state 2。固定 20H392 的两个入口都受 MobileGestalt `bluetooth` key 门控，旧缓存值尚未采到。下一次授权上机，先验证缓存 epoch 的 `X9 MGWIPE`、Settings 状态、开关和实际扫描。关机 H4 空回调崩溃单独跟踪。见 [Bluetooth README](x9/bluetooth/README.md)。
- **蓝牙（2026-11-27 离线续，分支 `radio/bt-audio-impl`，未上机）**：state=2 来源已静态分清——两个入口都是 `MGGetBoolAnswer("bluetooth")` 前置门控，为假时 CoreBluetooth 在本地合成 invalid、根本不建 Mach 连接，BluetoothManager 在 attach 前返回；不是 XPC 拒绝或 attach 失败。444 缓存的实际值仍未读出，陈旧缓存为首要解释（与 445 mgwipe 后可搜索互证），待下轮用新诊断直接读 Preferences 内该键答案判别。诊断已前移：ObjC hook 改为 add-image 回调内同步安装（444 是主队列延迟漏采），新增 `_attach` 进出与 MG `bluetooth` 答案两个只观察记录点（native hook 7→8）。433 teardown 空跳转已按首个调用点 0x1000f3b4c 落局部 guard（不填槽、不动 thunk 第二调用者），主机测试与整包构建通过。HFPAudioDevice 续查：实现在 stock bluetoothd 内、发布通道为 `com.apple.BTAudioHALPlugin.xpc`，缺的是原厂 HAL 插件在 X9 下的加载/实例化证据与 HFP/ACL/SCO 数据链验收，XPC 序列化未钉死，X9 侧 PCM consumer 保持 fail-closed 未写。
- **通话**：435/441 的 SIM2 在 ECPI130 后未振铃或接通，最终为 133/2172。新代码在 OPEN 后逐卡订阅 `4a01`，读取 `0a04/0a05`，并在 SIM2 异常拨出终态后采集同卡 `090f/0910`。ECPI133 保有通话身份与 END 归属。下一步对齐同卡 IMS 快照、RAT 和失败事件，运营商配置、IMS PDN/SIP、CC/CSFB 原因和双向音频待闭合。见 [通话桥](docs/call-ios-bridge.md)。
- **短信**：双卡存储列表 `0608=0x210000` 可来自 CPMS 或 CMGL 失败。先用 rev 284 无线诊断候选确认同卡 CPMS/CMGR，再对照投递及真实入站 `8601/8603`。SIM2 `0606=0` 只确认基带受理。见 [基带 README](x9/baseband/README.md)及[短信结果链](docs/baseband/sms-result-path-20261126.md)。
- SMS 入站 owner 静态复核（2026-11-26，`87ca29cb`，只读）：QMUX slot 在 `release_pending` 清零前不可复用，清零前先 `x9m_del()` 撤订阅，未证旧 routes 转给复用 slot；generation 栅栏实验已撤回。入队收执只证 host 队列接纳，不是 WMS37/物理 ACK/投递。
- **本轮增量**：`090f` 和启动 IMS `0a04` 查询超时后释放只读 token，迟到确认无法匹配新事务。可选 `4904` 仅记录逐卡 SIP 标量，不进入通话事件队列，其专用订阅效果待实机确认。短信终态仅等待主机收执时放行同卡下一项存储请求，原生未结束或结果不确定时仍保持串行。`0601/108` 缺 iOS owner。`4606` 与 `8603` 为不同基带路径，仍缺 `4606` 的 iOS 交付合同。

- 原厂初始化复现（`x9_factory_init`，2026-11-27 起默认开，`=0` 退出）：诊断会话（`~/radio-r287-20261127.txt`）确认 iOS 启动下双卡 IMS feature cache 全零（`raw=000000000000`）、注册快照 0；原厂基线（本机 `radio-baseline.txt`，2026-11-15）逐卡在 init 期发送 `0a1c`（仅 SIM1，tag 0x100 长 64 全零）→`0a18`（0x100=0）→`0a00`（0x100=0、0x102=`030300000101`），确认 `0a1d/0a19/0a01` 均有真实往返。本轮实现逐卡同序写入：六字节由聚合函数按本机原厂策略输入生成（VoLTE/VoNR/ViLTE/ViNR 开、WFC/ViWiFi 关、IMS SMS 与 eims 开），写后回读 `0a02` 缓存留证；注册证据仍归 4a01/0a04 观察者，配置 ACK 不写成注册。0a00 确认后逐卡补发原厂 IMS 承载 ACT（`0201`：APN_TYPE=2、URSP 描述子 DNN=ims，基线 18:38:15.635 实帧）；SIP UA 在原厂捕获中无独立 MD 帧，不虚构。短信 init 在配置包确认后、host-ready 前补发原厂 `0601` tag 0x108=1（同一门控）；原厂 `060f` CBM 捕获含未初始化指针字节，不复现且与 MT 投递无关。主机新增 `test_factory_init.py`（帧序、六字节、拒绝即停）通过；基带套件 18 项中 2 项错误与未改 main 相同（`test_call_owner_boundary`、`test_sms_pdu_class` 的 SDK 27.2 tapi 环境问题，非本轮引入）。候选 `radio-factory-r287b-20261127`（纯内核、allowlist 由已 stage 的 287 mailbox.json 再生、boot 参数 `x9_factory_init=1 x9_call_sip_diag=1 x9_sms_srr=1`，合计 607 字节恰在 mkpayload 上限内）未刷，待上机验收：写后缓存应为 `030300000101`，随后观察 4a01 注册变化、入站短信与 SIM2 拨号。

- 短信存储可用上报触发点对齐（分支 `radio/sms-mem-status`，未 push）：`0601{108=1}` 的原厂语义是存储可用上报（MD 转 `AT+EMEMS=1`，`handleReportSmsMemStatus` 按 slot 独立发送），不是 init 配置步。本轮新增 `x9m_mem_status_poll`，以 host-ready 声明为触发点（桥内与"主机存储可用"对应的事件；CFG IND 是 modem 侧就绪，方向相反不用），与 init 的 X9M_FACTORY_CFG 步以 `mem_sent` 去重、同 boot 同卡只报一次，失败不阻塞 host-ready。CMGR 假设链：EMEMS 未报 → ME 存储被视为不可用 → CMGR 按索引读被拒（0x210000）且 MT 被扣留（无 8601）；CPMS 查询正常与原厂 EMEMS 后收到 8601 为旁证，wire storage 0 映射 SM 存储为反证保留，因果未证明、不改 CMGR 行为；判别方法（报告后 CMGR 是否翻转、8601 是否出现、`x9_factory_init=0` A/B）已写入 docs/call-ios-bridge.md。主机新增 test_sms_mem_status 通过，基带套件仅 2 项预存 SDK 环境错误。
- 4606 家族投递合同（`x9_sms_ind=1`，默认关）：按本机 vendor 头厘清 0x46xx=无确认 IND 面（4602 NEW_SMS、4603 STORE_STATUS、4606 STATUS_REPORT、4607 CBM、4609 EXT_INFO），与 0x86xx CMD 面对偶；桥此前全部无人认领。本轮在门控下放行收件箱、逐卡 0x307 订阅 4602/4606、以合成 token 接入既有 WMS 投递/ACK 记账（不向 MD 发 RSP），4603 只留证打印；4607/4609 与 C2K 变体只记文档。主机新测 `test_sms_ind.py` 通过，套件无回归；候选 `sms-ind-r287-20261127` 已构建未刷。详见 [通话桥](docs/call-ios-bridge.md) 2026-11-27 4606 节。

## 5. 其他子系统

- **GPU / SharedEvent**：主线已有 SharedEvent 接线和 rev 284 Metal2Vulkan 热路径优化。止崩、高刷、性能和降温仍需匹配样本。见 [Metal README](x9/metal/README.md)及[SharedEvent 合同](docs/graphics/shared-event-contract-20261126.md)。
- **相机 / 触觉**：主线保留 SMMU 队列表复用与会话重开路径。非黑多帧及稳定退役未验收。`diag35` 提前 reset 实验仅有旧构建证据。它及三个 A/B/bisect 分支已删除，经过 `git bundle verify` 的归档位于 `x9/out/retained-worktree-artifacts-20261127/`。见 [相机 README](x9/camera/README.md)。
- **传感器 / 唤醒**：ALS、距离与姿态仍需物理动作对照。抬腕可先复核 SCP pickup type 75 的真实 ACK/DATA，触摸手势与 iOS 唤醒接受路径待证。
- **传感器极性收束（2026-11-27，分支 `feat/sensor-fixes`，未上机）**：复核全部实机日志（428–448、r286/r287）确认 ALS/Prox 的 SCP→HID 链本已在跑：SCP READY、LIST 枚举 TCS3720（ALS=type116 pwm_rgby、PS=type8）、ALS 首样本 dispatch（lux 216/237）、backboardd 实写 DetectionMode 且 ENABLE ACK 后有 DATA dispatch；两服务经板级默认表（`sweet_x9_arg` 板默认 x9_als=3/x9_prox=3）默认发布，`boot.json` 基础配置不带参数也发布。真正的功能缺陷在 **PS 极性**：旧 host 映射 `oneshot==0→near` 与固件 producer 证据相反——写 byte 0 的正是标有 `keep far status in high ir or strong lux` 的保远分支，且 byte→float→wire 序列化无取反；全部会话原始 oneshot 恒 0（含 steps≈11 的无反射样本，物理上必为远），旧映射等于常驻发布 near 且把真实遮挡事件反转（遮挡→oneshot 1→发布 far→不熄屏，与用户症状吻合）。已改 `near = oneshot!=0`，`x9_prox_pol=0` 可恢复旧映射做上机 A/B，init 打印生效极性、dispatch 日志续印原始 oneshot；诊断 sysctl 合成字节跟随生效映射。主机测试 9/9（含量 A/B 用例）。ALS 侧无解码缺陷证据（事件编码为原厂 IOHIDFamily 实现），本轮仅补 Product 属性与 lux ≥2× 变化 dispatch 日志（便于下轮仅凭 USB 日志验照度跟踪）；CoreBrightness 是否驱动面板属显示侧，下轮上机判别：遮/照 ALS 区看 dispatch lux 跳变与自动亮度动作、通话遮/移 PS 看原始 oneshot 0↔1 与熄/亮屏，必要时以 `x9_prox_pol=0` 对照。
- **自动亮度定位与修复（2026-11-27，分支 `feat/autobright-cb-seed`，未上机）**：反汇编 20H392 原厂二进制钉死三处：①设置开关由 PSCapabilityManager 对 MG `ambient-light-sensor` 的 capabilityBoolAnswer 门控（DBSBrightnessManager 两次查询、第二次决定 PSSwitchCell 创建），CB 同答案为假时直接 ignore DisplayBrightnessAuto——两症状可由一个假答案统一解释，而 MG 缓存的 capabilities epoch 元组只哈希 boot-arg 标志、不覆盖 ADT 内容，存在旧答案被永久保留的路径，已改名 epoch（20261126→20261127）强制重建一次；②CB 曲线偏好格式为 com.apple.CoreBrightness 域 DisplayPreferences→<显示 UUID>→AutoBrightnessCurve{Version,Lux1,Lux2,Backlight1,Backlight2}（DefaultCurves.plist 在 20H392 根盘不存在、内建 Ammolite 配置兜底，缺文件不是断点）；③CBDisplayModuleHIDiOS 从显示服务读 VendorID/ProductID/kUSBContainerID，我们此前全未发布（无 container ID 时 CB 每启动造 ad-hoc UUID，per-display 状态永远存不下），已在背光子服务+帧缓冲服务发布稳定合成身份。PID1 新增 CB 种子（x9_cb_seed 门控、create-only、已存在只探测打日志不改动）：DisplayBrightnessAuto=1 + 该 UUID 下的原厂曲线（Android DisplayDeviceConfig 拟合到 CB 两段式：256→0.3718、4096→1.0，最大误差 0.044；debounce/迟滞无 CB 偏好对应键、未移植）。主机测试 7/7（test_autobright_seed.py），display 既有 15/16（test_fill 为既有工具链环境失败）。详见 docs/brightness/auto-brightness-20261127.md，上机判别点（CB SEED 日志二选一、MGWIPE created=1、开关出现、手电筒跟随、两档量级）在该文末节。
- **USB / AppSync / 音频**：AppSync v6 有主机工具和运行时链，Mac 配对与安装待实测。双向通话 PCM 与原生蓝牙音频待接通。见 [AppSync](x9/appsync/README.md)、[USB](x9/usb/README.md)和[扬声器](x9/audio/README-speaker.md)。

- **APFS / 通话探针（2026-11-28，已合入，默认关，未上机）**：APFS 走 userdata 内 pinned 容器文件 + 第二 IOMedia 窗口（`x9_apfs=1`，需带 apfs extents 的私有 root manifest 重建），设计与回滚见 [APFS 设计](docs/2026-11-28_apfs-userdata-design.md)；通话音频探针 `x9_call_probe=1`（CCCI ch4、USIP EMI 签名、AFE 软件态），见 [通话音频链](docs/call-voice-audio-chain-20261127.md) 末节。boot-args 余量 27 B。
- **2026-11-28 上机（449–452）**：449 a2 corecrypto 拒绝 PRNG 注册后 pc=0；450 a4 shim 内 `read_random` 时内核 `prng_ctx/prng_funcs` 为 0（内核 PRNG 在 kext 启动时未装，原因未查）；451 a5（`read_frandom` 取种）**进桌面**：apfs 2142.140.9 启动、窗口 8192 MiB 读写、nx_mount 找到 checkpoint xid 2、`mount -P` 走 APFS（无 Data 卷）、usermanagerd 认 `UserVolumeAPFSNative` 但 `Failed to update userdata volume device (disk1)`、AKS sel125/120→0xe00002c7；另 driverkitd 崩 4 次。451（a5）与 452（r1，仅 `x9_call_probe=1`）均一点拨号即整机卡死，无 panic、日志停止，且**无 VOICE20/CallList46/CALLPROBE 行**——探针通话入口未执行；用户判断探针有问题，未区分（下一轮先跑同源不带 `x9_call_probe` 的对照）。用户要求：剩余未测项（skywalk、BT 194 s 修复、GPU acelite/coherent A/B、传感器极性/自动亮度、SIM2 MT SMS、ECPI129/CS）下次上机全部测完。
- **453（`allfix-20261128-r1`，main 52a67234，无探针/无 APFS）**：拨号仍整机卡死，**排除探针**。本轮拨号走得更远：86.766 s VOICE20 txn5 SIM2 → 0901 → CNF result 0 → 4901 ev130 → CallList46 state=1 发布（InCallService 起），之后约 3 s 日志在 89.756 s 中断，无 panic。卡死前 SpringBoard 打开 AppleM2ScalerCSCDriver、backboardd 渲染内存 ~0.8 GB 未失控，均非确证。与 445（同样拨号卡死、未见 VOICE20）同类，属既有间歇问题，447/448 曾正常。下一步：卡死后先取 pstore/console mirror 与 prior reset 原因，再定位。

## 6. 历史与交接

历史编号、精确命令和逐轮日志见 `git show bb5c8557:NOTES.md`。更早证据按 `git log -S'<关键字>' -- NOTES.md` 追溯。历史产物路径可能因清理失效，以 §1 为准。原始日志、设备标识、私有输入和备份不入 Git。更新本页时区分实机观察、推断、主机验证、候选就绪与功能验收。
