# USB live log reader

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

`usb_log.py` reads the PLJ110 kernel/LK log over USB EP0 with libusb
(`/opt/homebrew/lib/libusb-1.0.dylib`). Read-only; it never resets the device.

    python3 plj110/tools/usb-live/usb_log.py --output /tmp/N.txt

Restored on 2026-11-03 from the repository's former
`plj110/legacy/work/plj110-usb-live/` tree (removed in 81069e5). Historical byte-for-byte
comparisons against private/outside workspaces are not build requirements; current
inputs must stay in the repository's fixed `.local/` layout.
`test_usb_log.py` / `test_protocol.c` check the frame protocol (`log_protocol.h`).
