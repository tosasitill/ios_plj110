# 研究与设计文档

按主题归档。当前状态和下一步在 [../NOTES.md](../NOTES.md)，子系统契约在各 `x9/<子系统>/README.md`。
文件名不带日期；文中标注的轮次（rNN、日志编号）和 iOS 版本（20H392 = iOS 16，24A446 = iOS 27）说明证据来源。

| 目录 | 内容 |
| --- | --- |
| [ios27/](ios27/) | iOS 27 迁移：迁移计划、PAC 审计、Image4/rootdomain、启动日志、App 清单、蓝牙与无线/音频移植、蜂窝 Mav24、签名 IPA |
| [graphics/](graphics/) | 显示与 GPU：架构清单、ABI、缓冲管理、提交与 SharedEvent 契约、显示后端、120 Hz、NMV2 性能计划 |
| [telephony/](telephony/) | 通话与短信：iOS 通话桥、语音链路、SMS 结果/投递路径与逆向报告、iPhone X 5G SA |
| [network/](network/) | Wi‑Fi 评估与计划、蜂窝数据、IMS/WDS、关于本机网络信息 |
| [haptic/](haptic/) | 振动波形与手感调校 |
| [sensors/](sensors/) | 环境光、自动亮度 |
| [audio/](audio/) | 音频移植难度评估 |
| [media/](media/) | HEVC iOS 桥 |
| [storage/](storage/) | userdata 内 APFS 容器设计 |
| [reverse/](reverse/) | 其他逆向：指纹、NFC/Apple 服务、状态栏灵动岛、钱包交通卡 |

2026-12-15 删除了已过时的文档（sweet 项目、旧 General 图形线的阶段报告、旧交接）；需要时用
`git log --diff-filter=D --name-only -- docs` 找回。
