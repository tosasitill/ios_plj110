# Tile shading / imageblock 现状与语义映射（2026-12-21）

## 根因（r2200 日志）
- 能力报告诚实：`supportsFamily` 只报 Common1/Apple1/Apple2，
  `supportsTileShaders`/`supportsImageBlocks`/`supportsNonSquareTileShaders` 报 NO。
- 调用方无回退：cameracaptured 仍建 VCPRender（30 s）与 relightFullsizeInput
  （65/70 s）管线，统一日志 relight 断言失败。改能力报告救不了，必须真实现或
  让管线创建成功走降级路径。
- 编译失败真因不是 intrinsic 缺失：imageblock scratch 降级已存在
  （air_to_nir.cpp ImageBlockScratch），失败是 `tile dimensions unknown`——
  scratch 尺寸需要 imageblock 宽高，Metal 只在 encode 时经
  `setImageblockWidth:height:` 给，PSO 创建时未知。

## 本轮落码：compute imageblock 延迟变体
- PSO 创建遇 `tile dimensions unknown` 不再失败，defer 编译；
  encoder 存 `setImageblockWidth:height:`，首次 dispatch 按尺寸编译变体
  （local_size_override=w,h）并绑定，变体按 WxH 缓存。
- 语义：imageblock = workgroup shared scratch [sample plane][y][x]，
  跨像素读写靠 kernel 自身 threadgroup barrier（与 Metal tile memory 规则一致）。
- 日志探针：`PLJ110 NMV2 TILE: imageblock pipeline deferred` /
  `imageblock variant compiled WxH`。
- 未保持语义：render-pass tile dispatch（dispatchThreadsPerTile）仍 refuse，
  原因是 scratch 缺 attachment seed/writeback 接线——tile kernel 读到的应是
  前序 fragment pass 写进 color attachment 的 tile 内容，scratch 初始未定义，
  硬上等于读垃圾。补 seed 需 compiler prologue（own-pixel load attachment ->
  scratch -> barrier -> kernel -> barrier -> store back）+ planner 绑定附件纹理，
  是下一轮工程，不伪造。
- MSAA sample-rate 超编译 sample count、动态 rate/index/colour、coverage
  intrinsic 均 fail closed 并打印具体名字。

## AIR intrinsic 清单（air_to_nir.cpp 已实现/拒绝）
已实现：air.load.implicit_imageblock.*、air.store.implicit_imageblock.*
（含 .mask. 形式）、air.imageblock_data、air.store.imageblock.mask.*、
air.get_imageblock_width/height/samples。
拒绝（打印名字）：air.get_color_coverage_mask、air.get_imageblock_* 其余
coverage/slice 形式、动态 rate/index/colour、volatile mask store、
sample index >= 编译 sample count、多 [[imageblock]] 参数、
fragment [[imageblock_data]] 非 own-pixel 形式。

## 离线验证状态
- test_imageblock_scratch.cpp 已有 synthetic AIR 用例（implicit/explicit/
  无尺寸 fail closed）；Mac 无 Linux Mesa 输入，本轮未跑，记未验证。
- VCPRender/relightFullsizeInput metallib 不在 DSC（函数名在 framework 代码，
  metallib 在 cryptex 文件系统），本轮未提取到真实库离线编译，记未验证。
- 真机判据：日志出现 deferred + variant compiled，VCPRender/relight 无
  shader FAILED，cameracaptured 无 relight 断言，拍照/人像出图。

## 2026-12-21 render-pass tile seed/writeback 落码（未真机验）
- Tile PSO 创建不再 refuse：`MTLTileRenderPipelineDescriptor` 保存为延迟 PSO，
  首次 `dispatchThreadsPerTile:` 按 tile 尺寸、threadsPerTile、pass extent、
  layers 编译变体并缓存；binary archive tile 入口编译 16x16 canonical 变体。
- Compiler prologue/epilogue 与 tile kernel 同一 workgroup：prologue 把每个
  colour attachment 的每个 sample plane 经 `txf`/`txf_ms` seed 进 imageblock
  shared scratch，barrier 后跑 kernel，barrier 后经 bindless image store
  writeback。附件绑定在保留 TEXTURE 表项 120+i；kernel 直接用
  `[[texture(120..127)]]` 且 seed/writeback 时编译期精确报错。
- threadsPerTile 可小于 tile 像素数：seed/writeback 按 threadgroup 步长跨步
  覆盖 tile，pass extent 守卫边缘 tile；layered pass 用 array 坐标
  layer=workgroup_id.z；MSAA 逐 sample plane；coverage mask 在 extent 内返回
  全 sample mask、extent 外返回 0。explicit-layout 未标注字段零填充，
  colour 标注字段 seed/writeback。
- Planner 新增 opcode `DISPATCH_TILE=13`：pass 内 tile dispatch 把 render pass
  切段，第一段强制 Store 物化 load/clear/draw，tile kernel 以 compute 运行，
  再以 Load 重开同 pass 并恢复 draw 状态/绑定；显式 tileWidth/tileHeight
  被接受。Tile setters 走 compute-stage 绑定，附件以 raw non-sRGB view、
  level/slice/array view 绑到 120+i。
- 探针：`PLJ110 NMV2 TILE: tile pipeline created`、
  `tile variant compiled`、`dispatch tile=...`。产物 r2212 bundle strings
  已 grep 到三者，源码与产物均无 `tile shading is not supported`。
- 主机验证：`cargo test -p plj110nm-plan` 通过（tile split-pass 用例）；
  `test_imageblock_scratch` 主机运行通过（seed txf、writeback
  bindless_image_store、barrier、附件绑定、reflection、禁止 workgroup merge）；
  arm64e plugin r2212 编译/链接/签名通过。未提交、未刷机、未真机验。
- 仍精确 refuse/未证明：memoryless attachment seed/writeback、非零 offset
  tile threadgroup memory、tile ray tracing、depth/stencil imageblock 字段
  seed/writeback、field 类型与 attachment format 类别不匹配的完整校验、
  sRGB raw 语义与 MSAA/边缘/layered 的真机像素正确性。
  `supportsTileShaders`/`supportsImageBlocks` 仍报 NO，真机验收后再翻。
- 真机判据：VCPRender/relight tile PSO 创建成功，日志出现 tile variant
  compiled + dispatch，VCPRender/relight 无 shader FAILED，人像/拍照出图且
  内容正确；已知图案 identity transform 像素比对 seed->kernel->writeback。

