# AGENTS.md

> 本文件只规定“怎么在这个项目里工作”。项目背景与路线定义见 `docs/路线B-大纲.md` §1–§2。

## 新会话第一步（不要跳过）

0. 先跑 `date '+%F %T %Z (%z)'`、`git status --short`、`git log --oneline -5`，确认当前时间、分支与未提交改动。
1. 按顺序读：`docs/STATUS.md` → `docs/DECISIONS.md` 的 `active` 行 → `docs/PIPELINE.md` → `work/ps2x/UPSTREAM.md` → `docs/LEGACY-CLASSIFICATION.md`；`docs/路线B-大纲.md` 是冻结历史，只按小节或 ID 查，不要整篇读。
2. 向用户复述三句话：**现在做到哪、卡在哪、下一步建议**。复述前不要动代码。

## 与用户协作

- 用户说“讨论 / 先看看 / 想想” → 只分析、不改动；说“执行 / 继续 / 开工” → 再动手。
- 引用用户要求时用原话；不要替用户总结他没说过的话，也不要揣测动机。
- 用户点名“派子代理” → 立刻派；不要自己在主上下文里啃大文件或长日志。
- 回复简短；一次只给一条可复制的命令；不解释显而易见的东西。
- 删除、移动或覆盖用户数据（`roms/`、`work/recomp/out/`、`work/assets/`、旧二进制）前，先列清单并征得同意。
- 不扩大范围：只做被要求的事；不主动新建文档，确需新建先问。

## 硬规则

- **AI 不执行构建和游戏运行**：`tools/build.sh`、`tools/run.sh`、`tools/run_env.sh` 由用户执行；只读命令（git/grep/du 等）可用。AI 改完代码给一条命令。
- **先归因再改**：转译问题（函数入口/延迟槽/数据区/虚表）改 `work/recomp/p3fes.toml` 或 `work/ps2x/ps2xRecomp`、`ps2xAnalyzer` 后重新生成；runtime 只补硬件/系统服务。禁止在层 2 给层 1 的缺陷兜底。
- **不要轻易改 `work/ps2x/ps2xRuntime/include/ps2_runtime.h`**：改动会触发约 11772 个 TU 全量重编。改前先研究必要性（能否放到别的头、实现文件或转发声明里），并征求用户同意；确需还原头文件时间戳时用 `touch -d "2026-12-01" <file>`。
- **禁止用“写 guest 内存 / 伪造完成”绕过等待**：例如直接置完成标志、改显示状态。必须先归因，补丁带开关并征得同意；B 类补丁标 `TODO(re-eval)`，重生成后重新评估。
- **vendor 不就地魔改**：`work/ps2x/` 是上游快照，本地补丁必须记进 `work/ps2x/UPSTREAM.md`。
- **产物只增不改**：`work/recomp/out/<tag>/` 永不覆盖；`work/recomp/output` 是指向当前版的符号链接；`roms/` 只读、不入库。
- **探针默认安静**：新增探针必须环境变量门控，不得改变 guest 行为；临时探针用完标 `TODO(remove)`。
- **网络克制**：不整仓 clone 上游；检查更新只用 `tools/sync_upstream.sh`。
- **时间以系统时钟为准**：会话开始和写日期前跑 `date`；禁止凭记忆、旧文档或“上次大概”推断日期；文档用绝对日期，不写“今天 / 最近”。
- **按规范记录**：新结论加一行 `docs/DECISIONS.md`；状态变化重写 `docs/STATUS.md`；每轮实验追加 `docs/journal/YYYY-MM.md`。格式见 `docs/RECORDING.md`，不写叙述、不靠会话记忆；冻结的历史文档只读不改。

## 实验与探针

- 一次运行只验一个互斥假设；先给用户判读标准，再请用户跑。
- 钩子计数可能被 resume/重入污染：计数要绑定入口 pc 或事件类型，并与第二信号交叉验证。
- 不以“调用次数变多”当进展（legacy 版 `[rel68]` 521 次照样卡死）。
- 负结果（无效补丁、无效开关）也要写进文档，避免下个会话重试。
- 补丁必须可开关 A/B；默认值和用途写进 `tools/run.env` 或代码注释。

## 日志与证据

- 日志按 tag `grep`/切片，不整文件读；先看时间线和第一个异常。
- 结论必须给 `file:line` 或日志行；区分“已核实 / 推断 / 不确定”。
- 子代理结论先做 1–2 步廉价验证再采用；错就带着错误点重派。

## 工作方式（派发）

- 大范围搜索、反编译定位、读大量代码、长命令 → 派子代理，只要“结论 + 证据 + 不确定项”。
- 粒度 = 一个函数 / 一张表 / 一个映射；提示里预置路径、地址、已确认数据；“A→B→C 全查清”必须拆。
- 实现类任务按模块拆；不派“顺手把整块做了”。
- 长命令必须设 timeout；命令被推到后台就立刻 `StopCommand`。

## 常见坑

- `MPEG.cpp` 的 `FAST_READ32` / `FAST_WRITE32` / `FAST_READ16` 宏直接引用局部变量 `rdram`。使用它们的新辅助函数必须显式带 `uint8_t *rdram` 形参；同类宏还有 `getMemPtr(rdram, ...)`。
- Python 脚本：不用匿名 heredoc，先写到 `/tmp/<名>.py`；必须 `timeout 60s`；禁止 `while True`；跑完 `pgrep -af "python3 /tmp/"` 自检。
- 任何 AI 解码/抽取的图像（帧缓冲、纹理、对照图）必须交用户过目确认，不能自行判定“正确”。

## 提交与记录

- 每完成一个可验证步骤提交一次；前缀用 `docs:` / `fix:` / `chore:` / `refactor:`。
- 里程碑或结论变化更新 `STATUS.md`；每轮实验追加 `docs/journal/YYYY-MM.md`；新结论进 `DECISIONS.md`。文档之间用链接，不复制内容。
- `legacy/route-b`、标签 `archive/2026-12-08`、`work/ps2x-build-es2`（旧二进制）是唯一的旧行为参照，只读保留。

## 文档地图

| 文档 | 内容 |
|---|---|
| `docs/STATUS.md` | 分支、里程碑、活跃结论索引、下一步（**先读这个**） |
| `docs/DECISIONS.md` | 结论台账，只认 `active` 行；推翻旧结论不改历史行 |
| `docs/RECORDING.md` | 记录规范（四层结构、模板、更新时机） |
| `docs/PIPELINE.md` | 分层规则、产物版本、固定命令、闸门 |
| `docs/LEGACY-CLASSIFICATION.md` | 旧线 122 文件的 A/B/C/D/T 分类（参考） |
| `work/ps2x/UPSTREAM.md` | 上游仓库、快照提交、本地补丁记录 |
| `docs/路线B-大纲.md` | 冻结历史：路线定义与十轮实验（按小节查） |
| `docs/journal/YYYY-MM.md` | 非权威过程记录（从下一轮开始） |

## 交付格式

中文、简短；给结论和证据（文件:行号），不确定的地方明确标出；改完给用户一条命令，不解释显而易见的东西。
