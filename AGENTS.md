# AGENTS.md

## 这是什么项目

Persona 3 FES 日版（`SLPM_666.90`）的移植工程，走**路线 B**：用 PS2Recomp 把 MIPS 静态转译成 C++，再由自研 HLE 运行时补硬件/系统服务（GS、音频、CD、MPEG、IOP、调度）。目标后端 `gl33`（桌面/PSV）。这里**没有游戏源码**，只有转译产物和运行时。

## 新会话第一步（不要跳过）

1. 按顺序读：`docs/STATUS.md`（当前进度与下一步）→ `docs/PIPELINE.md`（分层/命令/闸门）→ `work/ps2x/UPSTREAM.md`（上游版本）→ `docs/LEGACY-CLASSIFICATION.md`（旧改动分类，仅供参考）。
2. 向用户复述三句话：**现在做到哪、卡在哪、下一步建议**。复述前不要动代码。
3. 需要历史细节再读 `docs/路线B-大纲.md`（legacy 记录，很长，按小节查）。

## 硬规则

- **AI 不构建、不运行**：`tools/build.sh`、`tools/run.sh`、`tools/run_env.sh` 由用户执行。AI 只改代码并给一条可复制的命令。
- **先归因再改**：转译问题（函数入口/延迟槽/数据区/虚表）改 `work/recomp/p3fes.toml` 或 `work/ps2x/ps2xRecomp`、`ps2xAnalyzer`，然后重新生成；runtime 只补硬件/系统服务。禁止在层 2 给层 1 的缺陷兜底。
- **不要改 `work/ps2x/ps2xRuntime/include/ps2_runtime.h`**：会触发 11772 个 TU 全量重编。确需还原头文件时间戳时用 `touch -d "2026-12-01" <file>`。
- **vendor 不就地魔改**：`work/ps2x/` 是上游快照，本地补丁必须记进 `UPSTREAM.md` 的表。
- **产物只增不改**：`work/recomp/out/<tag>/` 永不覆盖；`work/recomp/output` 是指向当前版的符号链接；`roms/` 只读、不入库。
- **探针必须可控**：新增探针用环境变量门控，默认安静；禁止无条件写 guest 内存来“让它跑”。临时探针用完标 `TODO(remove)`。
- **结论落文件**：阶段完成或得出结论就更新 `docs/STATUS.md`（必要时补 `docs/路线B-大纲.md`），不要只留在会话里。

## 工作方式

- 大范围搜索、反编译定位、读大量代码、跑长命令，派子代理，只要“结论 + 证据 + 不确定项”。
- 收到子代理结论先做 1–2 步廉价验证（抽查文件/行号），对就采用，错就带着错误点重派。
- 派发粒度 = 一个函数 / 一张表 / 一个映射；提示里预置路径、地址、已确认数据；出现“从 A 到 B 到 C 全查清”就拆。
- 实现类任务按模块拆，不派“顺手把整块做了”。

## 常见坑

- `MPEG.cpp` 的 `FAST_READ32` / `FAST_WRITE32` / `FAST_READ16` 宏直接引用局部变量 `rdram`。使用它们的新辅助函数必须显式带 `uint8_t *rdram` 形参；同类宏还有 `getMemPtr(rdram, ...)`。
- Python 脚本：不用匿名 heredoc，先写到 `/tmp/<名>.py`；必须 `timeout 60s`；禁止 `while True`；跑完 `pgrep -af "python3 /tmp/"` 自检。
- 任何 AI 解码/抽取的图像（帧缓冲、纹理、对照图）必须交用户过目确认，不能自行判定“正确”。

## 文档地图

| 文档 | 内容 |
|---|---|
| `docs/STATUS.md` | 分支、已完成、待办、未决问题（**先读这个**） |
| `docs/PIPELINE.md` | 分层规则、产物版本、固定命令、闸门 |
| `docs/LEGACY-CLASSIFICATION.md` | 旧线 122 文件的 A/B/C/D/T 分类（参考） |
| `work/ps2x/UPSTREAM.md` | 上游仓库、快照提交、本地补丁记录 |
| `docs/路线B-大纲.md` | legacy 十轮实验与结论（历史细节） |

## 交付格式

中文、简短；给结论和证据（文件:行号），不确定的地方明确标出；改完给用户一条命令，不解释显而易见的东西。
