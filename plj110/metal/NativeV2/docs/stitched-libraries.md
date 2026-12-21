# Stitched libraries（MTLStitchedLibraryDescriptor / function graphs）

2026-12-21 落码，未真机验。背景：r2200 日志 Maps 5 次 stitched library 被拒
（NOTES「NMV2 缺失 Metal 特性」第 2 项）；此前 `newLibraryWithStitchedDescriptor:`
在 PLJ110NMV2Library.mm 直接 refuse。

## 实现路线

与 `newLibraryWithSource:` 同一条路：原厂 MTLCompiler.framework 把 function
graphs stitch 成真 metallib，再走普通 library / pipeline / AIR→NIR→Mali 路径。

1. descriptor 校验（PLJ110NMV2Library.mm）：graphs/functions 非空；每个节点名
   必须是 descriptor 函数或同 descriptor 内的另一个 graph；output/argument/
   control 节点必须在 graph 节点表内（identity）。
2. 每个 descriptor 函数从其 library 的 metallib 提取 wrapped bitcode
   （PLJ110NMV2StitchedCore.h，纯 C++，主机单测覆盖 plain/FAT32/no-MDSZ；
   切片选择与 no-MDSZ span 规则与 mtlb_parser.cpp 的 parse_mtlb 一致）。
3. DAG 文本走 `_MTLDevice` 的 `newDagStringWithGraphs:`（ABI 先验
   `@24@0:8@16`，旧线 General 对 Core Image kernel 已实测此路）。
4. codegen request type 14（`plj110nmv2_stitch_metallib`，PLJ110NMV2Compiler.mm；
   请求布局与旧线 NativeMetalLibraryMethods.inc 逐字节一致，含尾部
   nums/ptfm/arid 三槽）。回复经既有 codegen 缓存（compiler UUID + 请求字节）。
5. 结果 metallib 用 `plj110nmv2_library_with_metallib` 包装，并核验每个 graph
   的 functionName 都在库里、类型已登记；缺一即拒绝并打日志。

Stitching 是编译期 inline `[[stitchable]]` 函数：不宣称任何 GPU 能力，
stitching 本身不宣称 function-pointer 能力（该能力由 function-id dispatch 真实现，见 visible-function-tables.md），不做 compute 模拟。反射、函数常量、
管线创建看到的都是普通 metallib 入口，无需 stitching 感知。

变体：`destinationBinaryArchive:`（同步/异步）与 `...SPI:` 委托主实现；
异步 completion 版改走 global queue（与 source 版一致）。

## 量化拒绝（不伪造）

每条都打 `PLJ110 NMV2 STITCH refused: <原因>` 并计入 libraries_refused：

- descriptor 函数不是我们的 MTLFunction（foreign，无 bitcode）；
- descriptor 函数带 function-constant 值或 specialized-name 别名
  （stitch 请求只带 plain bitcode；不烘焙常量、更不静默丢弃）；
- 节点名既不是 descriptor 函数也不是 graph；output/argument/control
  节点不在节点表内；graph 重名/无名/无节点；
- `MTLStitchedLibraryOptionFailOnBinaryArchiveMiss`（binary archive 尚不
  搜索 stitched 库；无此 option 时 archive 只是缓存提示、现编译是文档
  语义）。destination archive 不填充（见下）；
- DAG 序列化 SPI 缺失/ABI 不符；stitcher 失败；产出 metallib 缺 graph 入口。

## 未做 / integrator 注意

- `MTLBinaryArchive addLibraryWithDescriptor:`（PLJ110NMV2Pipelines.mm:655）
  仍 refuse——本线避开 Pipelines 文件。补法：构造 stitched library 后把
  每个 graph 入口按普通函数存入 archive（或先只委托
  newLibraryWithStitchedDescriptor: 验证可 stitch 再存）。在它补上之前，
  destination archive 不填充（日志探针会明说）。
- 后端 NmAirStitchGraph（air-to-nir）已支持 graph lowering，但
  PLJ110NmCompileRequest 无 stitch 字段、反射路径（Pipelines 的
  function_arguments）读 metallib——走原厂 stitcher 避免了这两处断链。
  若真机出现 FC 特化函数的拒绝探针，再考虑 graph lowering 作为第二路。

## 验收探针（真机日志）

- 成功：`PLJ110 NMV2 STITCH: graphs=N functions=M bitcodes=K dag=…B
  metallib=…B entries=name:type,…`（type 为 MTLFunctionType 数值），
  且 Maps 不再出现 stitched refused、目标管线创建成功出图。
- 拒绝：`PLJ110 NMV2 STITCH refused: <具体原因>`，按原因归类计数；
  compiler status 行含 `stitch=` / `stitch_failed=`。
- 对照：同一 descriptor 在旧线（General）CI kernel 路径已通；NMV2 若
  DAG SPI 不可用会明确报 serializer unavailable，而不是静默失败。

## 主机验证

`tools/tests/test_stitched_core_host.cpp`（已接入 run_host_checks.sh）：
plain/FAT32（新旧 slice 选择）/no-MDSZ 提取、畸形容器拒绝、type-14
请求逐字节布局。ObjC 两文件以 iPhoneOS SDK 语法检查（见本线报告）。
