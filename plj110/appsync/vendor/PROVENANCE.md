# Source attribution

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

Imported from `UniXNU/UniXNU`, commit
`0e2fb2bcdf11b104d28b0d4aae4f77a7945e3de5`, `scripts/appsync/`,
on 2026-11-12. Reference board: `UniXNU/UniXNU-sheng`, commit
`e8937177309d88c93b305a57bad147fd5fac8a86`.

The Objective-C hooks follow AppSync Unified's installation / FrontBoard /
LSApplicationWorkspace separation. Original AppSync authors: Karen/あけみ
and Linus Yang; upstream AppSync commit
`235aca6cddfbdc9fa87fcb5b2aec2df37ed6d65a`. These files are
GPL-3.0-or-later; see `LICENSE`. They are separately linked user-space
components, not relicensed under the repository's MIT license.

PLJ110 changes: arm64 iOS16 target, private runtime prefix and private build cache
in `signer.py`. `Signing.m` receives its signer path from the build command.
No sheng Apple executables, binary patches, board firmware or test fixtures
are imported. The source pins and archive SHA256 values of Procursus ldid,
OpenSSL and libplist remain in `signer-sources.json`; dependency licenses and
relinkable objects are retained by the signer builder.
