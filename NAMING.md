# PLJ110 命名规范

状态：定稿（2026-12-19，B1 落仓库根）。依据用户 2026-12-19 拍板：**全面只要
PLJ110，`plj110` / `plj110` / `PLJ110` 清零，编译产物除变量名外功能完全一样**。
本文件取代此前「分层定性 + 遗留 ABI 前缀冻结」的推荐方案；存量别名只允许作为
迁移中间态存在，最终提交前必须删除并通过清零核查（见 §7）。
本文件自身含旧名对照表（§2），属登记例外（§8），清零核查对本文件只查
对照表以外的散文。

冻结基线：`fc32d16945ba23d4911d5217e25bc7ce3d21501e`（r2176，未 push），
快照 `.local/plj110-rename-freeze-20261219T103507Z/`（含等价包与确定性预检）。
迁移由单一 integrator 串行写入主树：不建 worktree/分支、不 push、不刷机，
每批一个 commit，批次 diff 只含本批所有权文件。

## 1. 唯一命名轴

设备层只有一个名字：**PLJ110**（小写形式 `plj110`）。禁止：

- `plj110` / `PLJ110` / `PLJ110` 及其复合形（`plj110_*`、`PLJ110*`、`plj110_*`）；
- `plj110` / `PLJ110` 及其复合形（`plj110_*`、`PLJ110*` 类名、`plj110nm*`、日志前缀 `PLJ110 `）；
- 裸 `plj110` / `PLJ110`（`./plj110` CLI、`plj110-` 候选前缀、`PLJ110.md` 一律改 `plj110`）；
- 双前缀、旧名别名头、双读解析作为最终形态（中间态见 §6）；
- 新引入第三个设备代号。功能名（kernel/metal/tools/baseband…）不带设备前缀，
  现状保持，不在本规范改名范围内。

仓库名 `ios_plj110` 已合规，不动。

保留不动（裁决）：`unixnu` / `UniXNU`（上游项目名，含 `org.unixnu.*`）；
`NB` / `nmb`（NativeBridge 子系统标记，如 `NBBuffer`、`nmb_*`）；
硬件标识 `MT6993` / `MT6681` / `D93` / `SN220T`；上游代号
`963f` / `pan205` / `panvk` / `metal2vulkan` / `adrenometal`；
错误码与 ABI 数值（只改名，不改数值）。

## 2. 映射表（机械替换的唯一依据）

| 旧形 | 新形 | 例 |
|---|---|---|
| `plj110/`（顶层目录及一切路径引用） | `plj110/` | `plj110/kernel/` → `plj110/kernel/` |
| `.local/plj110/` | `.local/plj110/` | 日志/私有输入路径同步 |
| `plj110_<name>`（符号、boot arg、文件名） | `plj110_<name>` | `plj110_modem` → `plj110_modem` |
| `PLJ110<Name>`（类名、插件名、生成头） | `PLJ110<Name>`（PLJ110Camel） | `PLJ110GeneralMetal` → `PLJ110GeneralMetal`、`PLJ110IMS.inc` → `PLJ110IMS.inc` |
| `PLJ110_<NAME>`（env、宏、常量） | `PLJ110_<NAME>` | — |
| 日志前缀 `PLJ110 ` | `PLJ110 ` | `PLJ110 BRIDGE:` → `PLJ110 BRIDGE:`；验收脚本同步 |
| `plj110nm*`（NativeMetal 内部） | `plj110nm*` | 保留 `nm` 子系统标记，不引入第三轴；`NB`/`nmb` 本身保留（§1） |
| `plj110_<name>` / `PLJ110<Name>` | `plj110_<name>` / `PLJ110<Name>` | 双前缀直接塌缩为单前缀，不保留 plj110 段 |
| `plj110_<name>` / `PLJ110_<NAME>` / `PLJ110<Name>` | `plj110_<name>` / `PLJ110_<NAME>` / `PLJ110<Name>` | 含 overlay/recipe/prepare 标识 |
| 裸 `plj110` / `PLJ110` | `plj110` / `PLJ110` | `./plj110` → `./plj110`、`plj110-` 候选 → `plj110-`、`PLJ110.md` → `PLJ110.md` |
| 裸 `plj110` / `plj110` / `PLJ110`（散文） | `PLJ110`（句中按语法可用 `plj110`） | — |
| `Find X9`（产品名） | `PLJ110` | 严格清零，不保留事实性机型说明例外 |
| bundle id `org.plj110.*` / `org.ios-plj110.plj110.*` | `org.plj110.*` | 不用机械映射的 `org.ios-plj110.plj110.*` |
| sysctl `kern.plj110_<name>` | `kern.plj110_<name>` | 既有 `debug.plj110_*` 诊断节点改 `debug.plj110_*`，命名空间与语义不变 |
| 设备路径 `/private/var/plj110/` | `/private/var/plj110/` | 迁移清理同批 |
| 发现层插件 `PLJ110GeneralMetal<rev>` | `PLJ110GeneralMetal<rev>` | 新 revision 原子切换，不双注册 |
| 候选名 `plj110-<time>-<hash>`、`ios27-plj110-fileset-plj110-*` | `plj110-<time>-<hash>`、`ios27-plj110-fileset-plj110-*` | 解析器过渡期双读旧名，终态只认新名 |

映射必须可逆登记：每个被改名的对外标识（boot arg、日志前缀、设备路径、ADT 属性、
插件名、候选名格式）在迁移提交说明中列旧→新对照，供查历史日志时反查。
历史日志原文（`.local` 下的 unified/USB 日志）不改写，靠对照表反查。
正向映射多对一（`plj110_`/`plj110_`/`plj110_`/`plj110_` 都 → `plj110_`），
精确反向验证靠每批 manifest（变更行原文/新文 + 改名前后 sha256 + 路径映射），
不用无清单的规范反向冒充逐字节相等。

碰撞：机械改名存在同名碰撞（审计已发现 21 组，如双来源符号/同目录文件），
消解方案另线准备；每批 apply 前必须先消解本批碰撞并登记，禁止靠改名脚本
静默覆盖。B1 文档批不涉及代码碰撞。

## 3. 裁决口径（2026-12-19 拍板，逐条生效）

1. `plj110` → `plj110`（CLI、候选前缀、文档名全改，见 §2）。
2. bundle id 统一 `org.plj110.*`。
3. `Find X9` 清零，不登记保留例外。
4. `unixnu` / `UniXNU` 保留（上游名，含 `org.unixnu.*`）。
5. sysctl 主命名 `kern.plj110_*`。
6. 类名 `PLJ110Camel`。
7. launchd cache 走升级路径：改名批次须证明旧 cache 可就地升级，
   不靠删 cache 或伪造迁移标记过关。
8. boot-args defaults 化为前置：先把 boot arg 依赖收敛为 defaults/默认开启，
   再改名；不堆 boot 参数启用功能（长期约定）。
9. magic 等长升版单独批（B11）：magic 字符串改名须等长并升版本号，
   生产者/消费者同批，不混入其他批次。
10. `NB` / `nmb` 保留（NativeBridge 标记，不归一、不删除）。
11. iOS 16 登记例外、滞后迁移：iOS 16 旧线（20H392、`xnu/ios16`）命名迁移
    排在 iOS 27 主线之后，滞后期间按 §8 登记，不阻塞主线批次；
    文档 B1 已先行使用目标命名并加横幅说明。
12. 第三方 patch 排除：`third_party` 上游 patch/源码内容永不机械替换，
    我方 patch 文件名与 `+` 行仍须清零（见 §7）。
13. 错误码/ABI 数值不动：只改标识符与字符串名，数值、尺寸、布局不变。
14. 发现层 `PLJ110GeneralMetal<rev>` 新 revision 原子切换：
    插件发现名随新 revision 一次切换，allowlist/mailbox 配对同批，
    不双注册、不留旧名别名作终态。

## 4. 批次队列（串行，每批独立 commit、可 revert）

- B1 文档与注释：NAMING.md 落根；README/docs/AGENTS/NOTES 及子系统
  README/契约文档命名 token 机械更新 + 历史/迁移横幅；不动代码。
- B2 nfc + bluetooth（试点子系统）。
- B3 schema + 生成器（生成文件改生成器输出名后再生，不手改生成内容）。
- B4 metal rust/cpp。
- B5 kernel bsd/dev 叶子。
- B6 patch 纯改名（文件名与我方 `+` 行；第三方 patch 排除）。
- B7 kernel bsd/kern + patch 再生（overlay 改动同步 patch 镜像，
  prepared tree 查新名标记确认进镜像）。
- B8 iokit ABI（类名、matching plist、字符串查找点同批）。
- B9 ObjC/bridge + cleanup + launchd（launchd cache 升级路径在此验证）。
- B10 boot arg / defaults / ADT / 日志 / 候选名 / env（对外接口批：
  生产者/消费者同批，中间态不可刷机；boot-args defaults 化前置在此收口）。
- B11 magic（等长升版，单独批）。
- B12 目录迁移（`plj110/` → `plj110/`、`.local/plj110` → `.local/plj110`、
  symlink 与全部脚本引用同批）。
- B13 清零核查 + 五样总对账（对 B0 基线）。

文档先行（B1）的代价明说：B12 完成前，文档中的 `plj110/...` 路径与
`./plj110` 命令在树内尚不存在，靠每份文档的迁移横幅与 §2 对照表反查；
不得把文档已改名宣称为代码已迁移。

## 5. 状态口径（改名不许借机吹已通）

文档中的功能状态严格按 2026-12-18 **r2156** 三级口径，改名批次只动命名 token，
不动状态结论、不升级措辞：

- **真机成立**：开机无 panic、GPU 3286/3286、触摸 reports=80 err=0、蓝牙
  type0-installed（配对/A2DP/HFP 未验收）、内核 AWDL 已跑（≠ AirDrop 可用）、
  灵动岛 drawn black（provider 仍 Fallback）；
- **未通/阻塞**：AirDrop（wifip2pd Sandbox 循环、wifid 报 AWDL not supported）、
  Apple ID/APNs（akd -43004、BAA 卡 reference key、无 SEP/attestation，
  loopback 是否被 akd 使用未证明）、NFC（CORE_RESET errno=6）、
  Safari（r2156 未覆盖）、相机预览、振动/音频、短信/IMS（均未真机验收）；
- **落码未验**与「未覆盖」照实写，不推断。

r2176 及以后候选若有新真机结论，由 integrator 另行更新状态头，不混入改名提交；
NOTES.md 中较新记录在改名时只换命名 token，不重新定级、不背书。

## 6. 历史证据文档与迁移中间态

`docs/` 下带日期审计/逆向/计划文档一律按映射表改名引用，不整类登记例外；
每份被改的历史文档文首加横幅（原日期时点、结论不变、原文见 git 历史、
旧名反查见 §2）。证据链靠 git 历史 + 可逆映射保存，不靠原文 token。
提交 diff 须可审计为「仅命名 token + 横幅」。

别名头、boot arg 双解析、`.local` symlink 等只允许存在于迁移中间提交，
每处须在代码注释标注 `PLJ110-RENAME-ALIAS` 并登记到迁移清单；
清零核查把该标记计为未完成项，最终提交前必须为零。
文档批次与代码批次分开提交。

## 7. 等价验证与最终清零核查

构建确定性预检（冻结时实测）：同一基线两次 `./plj110 boot` 产物**不是逐字节
一致**——内嵌构建时间戳 VERSION 字符串使 boot.img/kernel.macho hash 必变；
两次构建 size 一致、`size -m` 逐 section 一致、strings 差集仅时间戳类行。
因此等价判据不用 raw hash、不用逐字节比对，用归一化五样：

1. 指令序列：反汇编去地址、符号名按映射表归一化后 diff 为空；
2. 重定位：数量与类型分布一致；
3. section 尺寸：逐 section 一致（字符串改名引起的 cstring 尺寸变化逐条解释）；
4. 对外字符串：strings 排序差集只含预期改名字符串；
5. 主机测试名单与结果：与基线 `host-test-results.tsv` 逐项对比，
   零新增失败（基线本身红：164 个 py 测试 78 pass，环境性失败两边一致不算回归）。

B1 纯文档批的等价判据：构建产物与基线五样归一化一致（预期仅时间戳类差集），
主机测试名单不变。构建命令 `./plj110 boot`（B10 前 CLI 仍为旧名），
禁止 `./plj110 build`（mailbox 升 revision 污染对比）；
普通构建前确认 `plj110_bt_root.inc`（现 `plj110_bt_root.inc`）不在树里，
蓝牙 root payload 不得嵌入普通候选。每批提交前扫 staged diff 的
`PRIVATE KEY` 与 `*.p12`，secret 永不入 git。

最终清零核查（B13）：扫描范围只取 `git ls-files`（tracked）文件名与文本内容，
大小写不敏感子串匹配 `plj110|plj110`（抓 `PLJ110`、`plj110nm` 等复合形）；
二进制只扫文件名、内部字符串走 §8 登记；`.patch` 分行类
（`+` 行与文件名必须清零，上下文/`-` 行逐文件登记）；
`PLJ110-RENAME-ALIAS` 计数须为 0；文档相对链接目标存在性校验。
「清零」口径指 HEAD 树 tracked 文件名与文本内容；git 历史、`.local` 历史日志、
已刷设备上的旧候选名不在口径内，报告时须明说，不得宣称「全仓无痕迹」。
主机等价不替代真机：全部批次后刷 `boot_b` 一轮合测，同一套日志标记对账。

## 8. 例外登记（逐条、有期限，非类别豁免）

凡能改名的必须改名；登记例外只解决「物理上改不了」（二进制内部）、
「改了即破坏上游对照」（第三方上下文）与「裁决滞后」（iOS 16）三类。
新增例外须 integrator 批准并写明理由与复查日期；例外未命中（已清零却仍登记）
或实际命中超过登记上限，清零核查报错。

| 例外 | 范围 | 理由 | 复查 |
|---|---|---|---|
| 本文件 §2 对照表旧名列 | `NAMING.md` | 映射表必须写旧名才能反查 | B13 后保留对照表，散文清零 |
| 外部专名 `ios-plj110` | `docs/ios27/migration-plan.md` 1 处 | 小米 13 `fuxi` 衍生项目名，改名即 falsify 出处 | B13 复核仍为外部指称 |
| 第三方 patch 内容 | `**/third_party/**`、vendor 上游原文行 | hunk 指向的上游路径/符号不归一；我方文件名与 `+` 行仍清零 | 每批 |
| 预编译二进制内部符号 | `kernel/prebuilt/*.o` 等 | 只能改文件名，内部符号无法改名，入 strings 白名单 | B5/B7 |
| iOS 16 旧线 | `xnu/ios16` 及 iOS 16 专属标识 | 裁决滞后迁移（§3.11），不阻塞 iOS 27 主线 | 主线清零后单独排期 |
| 生成文件 | `generated/*.inc/.h` | 改生成器后再生，不手改生成内容（B3） | B3 同批再生 |
| 历史日志与 git 历史 | `.local` 日志、已刷候选名 | 证据原文不改写，靠 §2 对照表反查 | 不复查，明说口径 |
