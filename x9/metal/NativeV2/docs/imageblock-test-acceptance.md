# ImageBlock 测试与验收设计（路5，2026-12-17）

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

## 失败基线（真机证据）
- cameracaptured `VCPRender`/`relightFullsizeInput` shader 编译失败：
  `unsupported AIR entry argument metadata for arg 0 (imgBlk)`
- 代码定位：`cpp/air-to-nir/include/air_to_nir/air_module.hpp` 的 `AirArgKind`
  无 ImageBlock，解析落 Unknown；`cpp/air-to-nir/src/air_to_nir.cpp:2087`
  bind_single_entry_arg default 分支 fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC)。
- ObjC 侧现状：tile pipeline 全 refuse（PLJ110NMV2Pipelines.mm
  newRenderPipelineStateWithTileDescriptor / addTileRenderPipelineFunctions），
  encoder setImageblockWidth/Height 非零 refuse，imageblockSampleLength=0。
  注意 cameracaptured 走的是普通 fragment + imageblock 参数，未必走 tile PSO；
  验收须分开测两条路径，不能只测 tile PSO。

## Host test 设计（cpp/tests/，并入 run_host_checks.sh 的 compiler 段）

### Fixture（MSL -> metallib，Mac 上 xcrun metal 编译后入库 cpp/tests/fixtures/）
1. `imgblk_read.metal`：fragment，`imageblock<half4> imgBlk [[imageblock_data]]`
   只读当前像素并输出。对应 VCPRender 最小形态。
2. `imgblk_rw.metal`：read_write，读后改写再输出（relight 类形态）。
3. `imgblk_layout.metal`：显式 imageblock_layout 参数 + 多 attachment 格式
   （half4 + float），测布局/stride 解析。
4. `imgblk_tile.metal`：tile kernel（[[kernel]] + imageblock），测 tile PSO 路径。
5. 负例：超大 imageblock（> 设备上限）必须显式 fail，不许静默截断。

### 断言（扩展 test_air_to_ir3.cpp 风格，新增 test_imageblock.cpp）
- 解析层：arg0 kind == ImageBlock（非 Unknown），type_name/access/layout 字段正确。
- 编译层：nm_air_compile 返回 NM_AIR_OK，ir3_bytes 非空；
  NIR dump 含 tile/imageblock load-store intrinsic（或降级 texture 路径的等价 op），
  无 unsupported 报错。
- 语义层（host 模拟或 golden IR3 对比）：read-only 输出 == 输入像素；
  rw 输出 == 变换后像素；同 tile 内写后读可见（tile memory 语义，非全局内存别名）。
- 回归：现有 test_plj110nm_unit/cache/capi + smoke 全过；boundary/tier1 suite 不退化。
- 构建：cpp/Makefile TESTS 加入 test_imageblock；run_host_checks.sh compiler 段追加运行。
  Mesa build 缺失时与现有 compiler tests 同样 skip 并打印，不许假绿。

## 真机判据（刷 boot_b 后，统一日志 + 上机操作）
通过须同时满足：
1. USB/统一日志无 `unsupported AIR entry argument metadata`、无 VCPRender/
   relightFullsizeInput 编译失败行；cameracaptured 无 shader fail。
2. 打开相机：预览有画面（非黑/非冻结），帧持续更新（frames 计数增长且为相机帧，
   注意与 DISPLAY TE 帧区分——上一轮 frames=234 是显示帧误报）。
3. 前后摄切换、拍照出图正常；Live Photo/人像（relight 路径）不崩。
4. GPU 无 submission uncertain/quarantine；present 帧率正常。
5. 若走降级 texture 路径：预览帧率与功耗记录在案，标注为降级而非原生 tile。

失败判定：任一 shader fail 行复现、预览黑屏、cameracaptured 崩溃重启循环，
即未通过；回滚只刷 boot_b 上一候选，不动其他分区。

## 风险与未决
- imageblock 完整语义（tile 内同步、布局、MSAA sample）是大工程；
  本设计只验收 cameracaptured 实际用到的子集，超集 fail 必须显式。
- fixture 需 Mac Xcode metal 工具链生成；生成命令与版本记入 fixture README。
