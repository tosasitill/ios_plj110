# diag15 CPU0 SError 静态审计

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

基线 db724205，实机 IMG_1799.heic。以实际 fileset `ios27-24A446-fileset-diag15/kernel.macho` 对照 `ios27-xnu-ram-r1/plj110-63090088a314/kext-kernel-diag15/kernel.macho`，路径均相对 plj110/out。下表采用 native 地址，三个屏显地址的对应指令在 fileset 中均按 +0x38b0000 核过。

| 现场 | native 指令和含义 |
| --- | --- |
| PC 0xfffffff00ac9b9fc | 0xfffffff0073eb9fc 为 b +0x14，前一条 0xd50347ff 为 msr DAIFClr,#7 |
| LR 低位 0x0ac9b9e0 | 0xfffffff0073eb9e0 为 get_preemption_level 调用后的 cbnz，符合未走 AST 调用的路径 |
| caller 0xfffffff00b4d6c98 | 0xfffffff007c26c94 是 arm64_implementation_specific_error 内的 bl _panic，返回地址恰在下一符号起点，不能据此判成同步异常 |

## 异常送达和处置

1. osfmk/kern/startup.c:889 的 spllo 经 0xfffffff007c13804 调 ml_set_interrupts_enabled，再跳到 ml_set_interrupts_enabled_with_debug。osfmk/arm/machine_routines_common.c:1126 清除 A/I/F 屏蔽。旧 8796 PAC r4 的 0xfffffe0008041d00 也执行 DAIFClr #7。PC 所在分支不访存。
2. ESR 0xbe000011 的 EC 为 0x2f。osfmk/arm64/locore.s:1404 的 fleh_serror 读取 ESR_EL1、FAR_EL1，调用 sleh_serror。异步异常的保存 PC 表示送达位置，不能据此或 FAR 指认原始总线访问。
3. osfmk/arm64/sleh.c:3420 传入 PLAT_ERR_SRC_ASYNC。实际内联路径在 0xfffffff0073e6d18 调 PE_handle_platform_error。由后续 panic 路径可知该调用没有返回 true，CPU 的 platform_error_handler 为空，0xfffffff0073e6d90 调入默认处理器。iokit/Kernel/IOPlatformIO.cpp:55 显示 provider 为空或其处理方法返回 false 均可产生此结果。现有证据不能区分两者。强行返回成功会丢失错误。

## 送达前已挂起

diag15 的 plj110_boot_sample 在 0xfffffff0072de9dc 起执行 DSB、ISB、MRS ISR_EL1、测试位 8，并在首次置位后冻结。302 位于 0xfffffff0073e0190，早于 console 头第一次读取。arm_init 在 0xfffffff007c25fb8 调 plj110_early_late_init，返回后立即把 21 传给 plj110_diag_checkpoint。后者先加 100 采样，再执行自身的 journal。故 121 是该函数入口，早于这次 journal。prev=302、pending=121 限定的是首次观察区间，不保证触发指令在区间内。

## 映射差异及证据限度

两版实际 ADT 的 dram-base 均为 0x100000000，console 为 0xaec0f000，长度 0x200000。8796 PAC r4 的 pmap_map_bd_with_options 查表 0xfffffe0007009370，WCOMB 对应 0x204。12377 在 osfmk/arm/pmap/pmap.c:1957 按 is_dram_addr 分流。0xfffffff0073c635c 起在 0x204 和 0x21c 间选择。console 与 pmsg 低于 dram-base，因而走 Device-GRE，区别于旧版 Normal-NC。两段按 16 KiB 取整后共享一页。diag15 的 0xfffffff0073dfd80 可能对 pmsg 头 +8 做 CASL，受头校验和容量条件约束。没有本次该分支实际执行或总线错误来源的直接证据。优先核查平台保留 DRAM 的页属性契约，不改变通用中断屏蔽、异常返回或持久化格式。

## 保留 DRAM 分类修正

`plj110/tools/mkadt.py` 为 segmented8g 写入 dram-base=0x100000000、dram-size=0x27fa00000。两版实际 ADT 一致。12377 的 `osfmk/arm/arm_init.c` 将它们用于 gDramBase 和 gDramSize，`osfmk/mach/arm/vm_param.h` 的 is_dram_addr 只覆盖此区间。PLJ110 的 ramoops 实际位于更低的保留 DRAM，范围由 `plj110/shim/config.h` 的 MT6993 记录确定。`plj110/shim/mmu.c` 也把包含它的 0x80000000 至 0xbfffffff 作为普通 DRAM。

| 请求 | 起点 | 末端（不含） | 16 KiB 对齐后 |
| --- | --- | --- | --- |
| console | 0xaec0f000 | 0xaee0f000 | [0xaec0c000, 0xaee10000) |
| pmsg 低半区 | 0xaee0f000 | 0xaee8f000 | [0xaee0c000, 0xaee90000) |

两者共享 [0xaee0c000, 0xaee10000)。请求方已对齐起点并将偏移计入长度，早期 io_map 在此处不会少预留一页。差异出在其下游 PTE 类型。补丁 0010 只对 PLJ110 高地址 RAM 配置、完全位于 [0xaec00000, 0xaef10000) 的 WCOMB 请求使用 Normal-NC、Outer Shareable。常规映射按页检查，早期映射检查整段。其他 MMIO、全局 DRAM 判断和分配器范围不变。保留原日志实现和异常处理。若同一异常继续出现，不能把页属性差异当作已证实根因。

## ramoops-map-r1 复现

实机转录仍是 ESR 0xbe000011，prev=302/0xaec0f000 pending=121/0。r1 的 native 指令 0xfffffff0073ec9f8 解除屏蔽，0xfffffff007c27c94 调用 panic。仅改变页属性没有消除故障。

r1 在 0xfffffff0073e0464 映射 pmsg，随后从返回 VA 加 0x3000 读取头。头校验和容量允许时，0xfffffff0073e04bc 调入 plj110_diag_journal，0xfffffff0073dfeb8 令 x11 指向头偏移 8，0xfffffff0073dfec0 执行 CASL。此时目标物理地址为 0xaee0f008。8796 的对应比较交换为 LDXR/STLXR。两者均为原子读改写，不能仅凭指令差异断定硬件拒绝哪种访问。

r2 保留同一映射，将比较交换移到可缓存内核变量 diag_pmsg_pub。初值继承已校验的 pmsg 长度。头的 size 和 start 仍按原格式发布。静态对象的重定位和指令显示 CASL 与 LDAPR 以 diag_pmsg_pub 为目标，头偏移 8 和 4 分别使用 STLR。此变更不跳过 SError，也无法证明 r1 实机已执行该条件分支。
