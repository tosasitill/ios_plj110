# PLJ110 手电筒（MT6379）

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

## iOS 27（24A446）：驱动节点就绪，控制中心点灯尚未验证

**真机 r94 · 2026-12-14。** 启动后 0.329 秒创建手电筒节点。模式 3 初始为关灯；
1.008 秒报告 `bridge unavailable errno=30`。在约 57 秒的记录里没看到写端打开、
档位回执或实灯亮灭的证据。这段日志不能定位按键无响应的原因。

**Mac 回归 · 2026-12-15。** [写端生命周期测试](test_torch_owner.py) 在内存中验证了
观察者与写端独立关闭、过期标识拒绝和关闭保护。它不控制实体灯，也没有接通系统服务。
此处只讨论常亮手电筒，不含拍照闪光或频闪。

## iOS 27：把系统、驱动和光学结果分开

r93 USB 记录显示 MT6379 被识别、设备节点就绪，但旧桥安装报 EROFS。
`cameracaptured` 创建 SpringBoard 的 AVFlashlight 对象时两次无法加载
`CaptureDeviceCreate`。同轮归档 +33.532 秒的初始化通知原始值是
`FlashlightAvailable=0`、`FlashlightOverheated=0`、`FlashlightLevel=0`。
这是初始状态，不是用户按键的时间戳。未看到驱动 writer 或点亮确认，
不能将其解释为权限被拒、热保护触发或灯珠故障。
本机 UniXNU 参考 7b12379、e893717 未发现可直接适用的后端。
旧 20H392 配置不提供本系统服务；本次不修改、不安装旧桥，也不发布系统能力。

- [Capture27](../camera/capture27.h) 的 `PLJ110Torch27GetDeviceStatus` 只读获准宿主传入的
  已有 AVCaptureDevice。无对象或断连返回 ENODEV，未授权返回 EACCES，不弹窗、
  不发现设备、不配置相机。成功时分别看 hasTorch、available、active 和 level。
  这是应用可见的 AVFoundation 状态，不是控制中心的请求回执。
- `PLJ110Torch27GetStatus` 查询驱动快照。没有会话则临时只读打开；有会话就借用原描述符。
  两个查询在错误时清空输出，调用方必须先检查返回值。快照可读不等于有写权限。
  `PLJ110_TORCH_OFF_FAILED` 或 `PLJ110_TORCH_LEVEL_UNKNOWN` 表示不能确认档位，不可当成已熄灭。
- 独立 `torchctl27` 只含 status、raw、wait，不含旧 AV 路径，不自动切换入口。
  无参数和 status 只查快照。退出码 0 表示完成相应操作；1 表示设备或回执错误；
  2 表示参数错误，整串参数通过检查前不打开设备。状态查询成功仍要读 state 和 flags。
  显式写入与 `PLJ110Torch27Set/Stop` 共用验证：开启前核对模式、标志和设备身份，
  写后核对通道、使能、电流档及限制，等待后复核。错误不重试点亮；
  明确关灯不依赖成功预检，流程退出前确认关灯并关闭写端，无法确认时报告失败。
  不扩写权限，不更改限流、温控或 watchdog。驱动回执不代表真实光输出。

### 独立写端生命周期（主机验证）

r94 的 XNU `spec_close_internal` 只在字符设备最后引用关闭或被撤销时调用
`d_close`。旧版状态观察者比写端晚关时，关闭回调可能只带读标志，漏掉关灯和释放，
使下一次打开写端返回 EBUSY。此问题由内存模型复现，不是 r94 按键失效的实机归因。

模式 3 的同名设备沿用原权限，以 devfs clone 隔离每次查找的 vnode。
复制同一描述符仍共享生命周期；独立观察者不会拖延写端的最后关闭。
写入需同时匹配写端设备、原进程唯一标识和原有的身份条件。只有该设备的最后关闭
或撤销才负责关灯；失败仍锁存并由原 watchdog 接手。24 位次设备号不复用，
耗尽后拒绝新查找。模式 1、2 不改变。此更改没有为系统服务增加授权。

`python3 -I plj110/torch/test_torch_owner.py` 提取实际注册、开关和关闭回调，
使用内存 XNU/PMIF 替身验证关闭次序、独占、状态观察、旧标识及保护逻辑，
不运行硬件、线程或完整内核。

### 主机验证和独立构建

在仓库根目录选新输出目录 d。以下两项 macOS 测试只使用内存设备；
测试中 CLI 的拒绝和回执错误是预期分支，最终退出状态应为 0。

```sh
export DEVELOPER_DIR=/Library/Developer/CommandLineTools
export SDKROOT="$DEVELOPER_DIR/SDKs/MacOSX.sdk"
xcrun clang -O2 -fobjc-arc -Wall -Wextra -Werror -fsanitize=address,undefined -framework Foundation plj110/torch/test_torchctl.m -o "$d/ctl" && "$d/ctl"
xcrun clang -O2 -fblocks -fobjc-arc -Wall -Wextra -Werror -fsanitize=address,undefined -framework Foundation -framework CoreMedia -framework CoreVideo -framework AVFoundation -framework QuartzCore plj110/camera/{test_capture27_preview.m,camera_isp.c} -o "$d/preview" && "$d/preview"
```

切换到 Xcode 15 的 DEVELOPER_DIR 并 unset SDKROOT 后，以下只生成 arm64e
独立工具和库，不生成旧桥，不安装、不操控设备：

```sh
python3 -I plj110/torch/build.py --developer-dir "$DEVELOPER_DIR" --standalone --out "$d/direct"
python3 -I plj110/camera/build.py --developer-dir "$DEVELOPER_DIR" --capture27 --out "$d/provider"
```

### 分层实机验收（待获准、未执行）

1. 先保留真实按键前后完整同一次日志，标记开关时间。分别看 SpringBoard 操作、
   相机服务的可用性与档位变更、驱动 writer 的 errno 及 requested/confirmed。
   不用初始化通知代替按键。核实实体灯亮灭；无对应记录时明确哪一层缺证。
2. 另用获准宿主查看已有设备状态及独立驱动快照，勿在按键验收时占用独占写端。
   两端返回值独立记录，不把驱动就绪改报为系统可用。
3. 只有在另行获准点灯后，才在独立入口显式短时开关，记录设置与关闭读回、
   超时/故障标志及实灯结果。遇到不可用或保护停机，停止测试，不自动重试。

## 以下为历史 20H392 桥说明，不是 24A446 的系统接入路径

## 启动模式

在已有完整启动配置上增加一个 `--boot-arg`，不要丢失 Wi-Fi/GPU/蜂窝参数：

| 参数 | 行为 |
|---|---|
| `plj110_torch=0` / 不传 | 不映射闪光灯寄存器、不建 `/dev/plj110-torch`、不注入 mediaserverd |
| `plj110_torch=1` | 只读 MT6379 身份、ITORCH、使能、故障状态；只读设备节点，不发布 flash 能力 |
| `plj110_torch=2` | 有新鲜且安全的电池样本时自动点一次 **25 mA / 2 s**；无样本则 15 s 后跳过，不开放用户写入 |
| `plj110_torch=3` | 发布 flash 能力和 `/dev/plj110-torch`，PID1 安装自有桥并只向 mediaserverd 添加注入环境；**启动时不点灯** |

`plj110_torch_ch=0..2` 选择单路，默认 0；实际接灯通道仍需确认。
`plj110_torch_ma=25..100` 设置单路最大电流，默认 100 mA，向下取 5 mA 档。
`plj110_torch_s=1..30` 设置连续点亮上限，默认 15 s。模式 2 固定 25 mA / 2 s。
模式 2 会主动点灯，应先完成模式 1 读回，再明确选择它。

## 数据路径

控制中心 / `AVFlashlight` → 原生 flashlight Mach service → mediaserverd 的
`FigFlashlight` → 仅供 flashlight 的 vendor / stream → `TorchLevel` →
`/dev/plj110-torch` → PMIF-P SWINF2 / SID14 → MT6379 ITORCH 与 FLED_EN。

- 本机捕获的 DT 描述 `mediatek,mt6379-flash`，三路最大 torch 电流均为 400 mA。
  初版主动限到 **单路 100 mA**，不搬 hackios 的 Qualcomm PM8350C 寄存器。
- MT6379 `DEV_INFO & 0xf0 == 0x70`；ITORCH=`0x204 + channel*3`，
  电流=`25000 + code*5000` µA；FLED_EN=`0x20e`，torch bit4，通道 bit(2-channel)。
  写白名单只有选中路的 ITORCH 和 FLED_EN，启动继承了使能/故障则拒绝写模式。
- 内核复用 gauge/touch 的 `PLJ110PMIFAcquire/Release`，同址写后等待 9 µs 再读回。
  缺失、超过 15 s 的电池温度样本，或温度不在 `[0,45)` °C，拒绝点灯。
  点灯期间每 100 ms 检查硬件故障、使能状态、温度与持续时间。
- 模式 1 的 ABI 是启动时只读快照；继承的点亮状态也按选中通道解码，
  超出本功能限流时 level 截到 1000、`current_ua` 保留实际值。
  strobe/未定义电流码和熄灭读回失败不会在 `read` 中伪报 0，而是返回 EIO。
- 连续超时后必须明确请求 0 才能再次开启；改亮度不延长超时。
  故障和通信错误锁存到重启；未确认熄灭保留 `OFF_FAILED`，不伪报已关。
  writer 关闭也尝试熄灭；仅 root 或 mobile 身份的 mediaserverd 可打开 writer，且只允许一个 writer。
- `media_bridge.m` 使用本机 20H392 的 CMCapture UUID、原方法地址、7 个准确返回地址，
  保留非空原 vendor；其他捕获调用仍返回原结果。stream 写入错误原样返回 FigFlashlight。
  同时采用 hackios 的定点 portrait prewarm 跳过，不添加其音频/视频/相机替换。

## 构建和手动复核

这是 iOS 16（20H392）旧流程；iOS 27 一轮使用 `./plj110`（[plj110/build/PLJ110.md](../build/PLJ110.md)）。
当时常规 `plj110/build/build.py kernel|all` 自动构建 iOS 16 arm64 桥和 `torchctl`。
桥约 71 KiB，内嵌内核，生成头被 gitignore；torch 本身不改变 Metal 插件，当时的 iOS 16 allowlist 为 **280**，
kernel-only 且 allowlist 不变时无需 mailbox。完整设备候选使用 `boot-device.json` 和新的 `--name`。
iOS 27 的插件允许列表现在是 `plj110/kernel/generated/plj110_render_external_manifest.h`（修订 2103）。

只构建工具也可以（工具路径由仓库私有配置提供，不硬编码用户目录）：

```bash
python3 -I plj110/torch/build.py --developer-dir <Xcode15>/Contents/Developer \
  --out plj110/out/torch-tools-<unique-name>
```

模式 3 在可写 iOS 根盘创建自有 `/private/var/plj110/torch/libplj110-torch-<内容哈希>.dylib`。
不覆盖不同内容或符号链接，不改 Apple 文件、launchd plist 或分区布局；每次注入前再验证内容和权限。
`torchctl` 不自动安装、运行；部署后可手动运行：

```bash
torchctl status
torchctl av 0.25 wait 1 av 0 status
# 只有没有 mediaserverd writer 时，root 可测原始驱动：
torchctl raw 250 wait 1 raw 0 status
```

日志先后应出现 `PLJ110 TORCH: ... ready`、`bridge install ... errno=0`、
`mediaserverd bridge environment appended`、`PLJ110 TORCH MEDIA: ... hook installed`、
`FigFlashlight-only vendor created`，最后是请求与 **confirmed current / enable**。
应同时观察实体灯；`AVFlashlight` 返回成功或按钮出现均不能单独作为验收。

## 未解决边界

- 未验证 PMIF 写入权限、实际 LED 通道、点亮、亮度、熄灭、控制中心 RPC 和 mediaserverd 稳定性。
- MobileGestalt 的已有磁盘缓存可能仍说没有 flash；**本功能不自动删除缓存**。
  如需使用已有 `plj110_mgwipe=1`，先单独确认该删除操作。
- watchdog 在内核正常调度时有效。**内核 panic / 停调度时的可靠熄灭尚未实现**，
  不能将软件超时称为硬件安全定时器。硬件限流/热保护仍由 PMIC 保留。
- watchdog 自主熄灭尚未主动发送 FigFlashlight level 通知，UI 可暂时保留旧档位；以 `/dev` 状态和实体灯为准。

## 参考

- UniXNU `ae68700` 和 `f0721e9` 本地参考未发现可直接移植的 torch 后端；复用项目已移植的 AMFI dyld 策略与原生根盘集成方式。
- hackios-xnu-kernel `c84b463`：`hakios.torch.c`、`inject_media.c`、`torch_test.c`、loader 的 `/product/camera/flash` 元数据。用户态派生部分保留 `LICENSE.hakios`。
- OPPO modules `4d505a42`：`drivers/leds/flash/leds-mt6379.c`、`drivers/mfd/mt6379{,-spmi}.c`。
- 本机 20H392 CMCapture 的已抽取符号和原 cache 指令；私有定位材料在 `.local/plj110/work/torch-20261110/`，不入 git。
