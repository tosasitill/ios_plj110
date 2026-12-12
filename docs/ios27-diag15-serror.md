# diag15 CPU0 SError 静态审计

基线 db724205，实机 IMG_1799.heic。以实际 fileset `ios27-24A446-fileset-sweet-diag15/kernel.macho` 对照 `ios27-xnu-ram-r1/sweet-63090088a314/kext-kernel-diag15/kernel.macho`，路径均相对 x9/out。下表采用 native 地址，三个屏显地址的对应指令在 fileset 中均按 +0x38b0000 核过。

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

diag15 的 x9_boot_sample 在 0xfffffff0072de9dc 起执行 DSB、ISB、MRS ISR_EL1、测试位 8，并在首次置位后冻结。302 位于 0xfffffff0073e0190，早于 console 头第一次读取。arm_init 在 0xfffffff007c25fb8 调 sweet_early_late_init，返回后立即把 21 传给 sweet_diag_checkpoint。后者先加 100 采样，再执行自身的 journal。故 121 是该函数入口，早于这次 journal。prev=302、pending=121 限定的是首次观察区间，不保证触发指令在区间内。

## 映射差异及证据限度

两版实际 ADT 的 dram-base 均为 0x100000000，console 为 0xaec0f000，长度 0x200000。8796 PAC r4 的 pmap_map_bd_with_options 查表 0xfffffe0007009370，WCOMB 对应 0x204。12377 在 osfmk/arm/pmap/pmap.c:1957 按 is_dram_addr 分流。0xfffffff0073c635c 起在 0x204 和 0x21c 间选择。console 与 pmsg 低于 dram-base，因而走 Device-GRE，区别于旧版 Normal-NC。两段按 16 KiB 取整后共享一页。diag15 的 0xfffffff0073dfd80 可能对 pmsg 头 +8 做 CASL，受头校验和容量条件约束。没有本次该分支实际执行或总线错误来源的直接证据。优先核查平台保留 DRAM 的页属性契约，不改变通用中断屏蔽、异常返回或持久化格式。
