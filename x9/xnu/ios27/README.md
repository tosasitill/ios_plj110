# X9 iOS 27 内核与 KEXT

这个构建入口产出主机参考内核。平台目标是 PLJ110 的 LK 直启、arm64e、16 KiB XNU 页。当前补丁集基于公开的 `xnu-12377.121.6`，沿用 UniXNU 的通用机型配置作为编译基座。X9 补丁显式选择 16 KiB granule。X9 的启动 ABI、驱动 overlay、密钥生命周期和设备打包尚在迁移。

原厂捐赠输入固定为 iPhone17,1 / D93AP / 24A446。原厂镜像是 Darwin 27.0.0、XNU `13432.2.10~2` 的 arm64e fileset。Apple 公开仓库已核对 `12377.121.6`；未找到 `13432` 标签。两个版本之间的符号和 KPI 需要逐项核对。 [Apple XNU](https://github.com/apple-oss-distributions/xnu/tags) · [UniXNU arm64e](https://unixnu.com/porting/arm64e)

## 构建主机参考

```sh
x9/xnu/build-xnu.sh ios27 ios27-xnu-reference-r1 prepare
x9/xnu/build-xnu.sh ios27 ios27-xnu-reference-r1 build
x9/xnu/build-xnu.sh ios27 ios27-xnu-reference-r1 reference
x9/xnu/build-xnu.sh ios27 ios27-xnu-reference-r1 kext-kernel
```

每次准备使用新的 `x9/out` 名称。脚本固定 UniXNU 和 Apple XNU 修订，在工作目录应用 [补丁顺序](unixnu.series) 及 X9 的 16 KiB 配置。源码之外需要 Xcode 的 iPhoneOS SDK、Apple linker、可处理 `-mach_msg2` 的 MIG、Clang 和 LLVM 22 libclang。当前主机构建使用 Xcode 15 SDK 和链接器、Command Line Tools 的 Clang/MIG，并从固定 iig-port 源码构建 IIG。IIG 版本变化后应使用新输出目录，保留之前的构建记录。RELEASE 参考有独立的对象目录，可通过 `X9_IOS27_REFERENCE_LTO=1` 显式选择 LTO。

## 私有输入与 KEXT

用固定修订的 XnuPrelink。下面用一次性 scratch 路径作示例。

```sh
git clone https://github.com/UniXNU/XnuPrelink.git x9/out/ios27-prelink-tool
git -C x9/out/ios27-prelink-tool checkout --detach 34c80648e10bb08c13c44502e165fab37342049f
python3.13 -I x9/xnu/ios27/donor.py import --prelink x9/out/ios27-prelink-tool
python3.13 -I x9/build/prepare-local.py --check --ios27
python3.13 -I x9/xnu/ios27/donor.py check --prelink x9/out/ios27-prelink-tool
```

导入器按 D93AP 的 Customer Erase Install identity 从 Apple CDN 按 ZIP 范围下载 BuildManifest、KernelCache、DeviceTree、StaticTrustCache 和 SystemTrustCache。核对 BuildManifest SHA-384，解压后检查 pinned arm64e fileset 的 SHA-256。输入收在 `.local/apple/ios27-24A446/`。KEXT 迁移首批选择 APFS、IOStorageFamily、corecrypto。依赖闭包直接从手机 fileset 读取；目前是 20 项，包含 7 个 KPI 元数据项。iPad 映射用于研究匹配方法，手机映射以原厂文件和新内核的实际内容生成。

`donor.py prelink --prelink TOOL --kernel NATIVE --reference RELEASE --name NAME` 将严格匹配交给固定的 XnuPrelink。输入需要 `kext-kernel/kernel.macho`（含 split-segment relocations 和 authenticated fixups）及 `reference` 生成的带符号 RELEASE 内核。 `--storage-only` 先验证 IOStorageFamily 的最小闭包；输出目录中的 map 与报告记录失败。存在未解析引用时工具保留报告，退出失败。随后仍需验证 authenticated fixups、16 KiB 映射及 X9 载入约定，才能制作设备镜像。

## 首轮主机结果

DEVELOPMENT、用于匹配的 RELEASE 和独立的 KEXT 输入内核均已链接。生成的 XNU `assym.s` 写明 `PGSHIFT=14`。RELEASE 参考保留已定义符号，省去生产导出清单，避免把通用配置缺少的 67 个 Apple 专用导出当成未解析的代码调用。

- 完整 APFS/存储/crypto 闭包完成静态配对（9,753 个函数、1,193 个数据），在布局阶段失败。新内核的 `__DATA_CONST` 超过 donor fileset 前部空间，碰到 AppleARMPlatform 的只读常量。该映射需要按 PLJ110 的 16 KiB 内核重新布局。
- IOStorageFamily 最小闭包在带 chained fixups 的输入上通过前面的布局及重定位步骤，随后在 corecrypto 所需的内核 HMAC 字段检查停止。加回 corecrypto KEXT 仍遇到同一检查。需要核对启动内核的预期校验字段及生成顺序，保持校验有效。
