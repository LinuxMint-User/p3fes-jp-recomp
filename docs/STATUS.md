# 当前状态

> 最后更新：2026-12-13（改本页前用 `date` 核对）（改本页前用 `date` 核对）。
> 现行结论以 `docs/DECISIONS.md` 的 `active` 行为准；本页只做索引，不写历史。
> 记录方式见 `docs/RECORDING.md`。

## 分支与产物

- 默认分支：`main`（新克隆直接检出）；旧线：`legacy/route-b`（已推送），标签 `archive/2026-12-08`（已推送）。
- 远端：<https://github.com/LinuxMint-User/p3fes-jp-recomp>（public，整体 GPL-3.0；PDF 与 `work/game` 不入库）。
- 转译产物：`work/recomp/out/2026-12-10_2137/`（auto-only，本地归档、不入库，只读，含配置与清单），`work/recomp/output` 指向它。
- 上游工具：`work/ps2x`（ran-j/PS2Recomp 快照 `f891b34`），见 `work/ps2x/UPSTREAM.md`。

## 里程碑

| 阶段 | 状态 |
|---|---|
| 启动 | 通过 |
| 标题 | 通过 |
| OP | 通过（C-152/C-153）：`0x1000B400` 补 DMA 完成语义后 OP2 完整播放；播完尾跳 `0x5016C0` 已入函数表，可进标题 |
| 3D | 部分到达（2137 auto-only 与 2110 行为一致）：新游戏可显示坏掉的 3D 画面；2D 对话框/立绘正常，但首句语音循环、事件片段被周期性重播（C-166/C-167） |

## 当前主线（切换：借存档进 3D 场景，先修 3D 显示；首句语音循环暂停，C-190）

1. C-157：生成期扫描 `main` 段非代码区，连续 ≥3 个指向已解码指令的字视为指针表，注入入口集；`0x5016C0`、`0x3AC…` 仍显式登记。
2. 新基线：新游戏有 UI、坏 3D 画面、2D 对话首句语音循环；无 `missing-target`。
3. 重播根因已收敛（C-167）：K 引擎节点 FSM `0x1B9620` 反复挂载 EventViewer → `0x36ED20` → `0x393D20` 把事件状态与 mesno 复位（首句）；3D 画面损坏单独排队。

## 旧线索（OP 供给链，已被 C-116 收敛为下游）

1. 位置时钟：`out1 = 消费字节累计(sum)/2`，写侧已满 0x4000、`563FD0` 每帧在跑；运行期链表恒空（C-093～C-096）。
2. 供给断点：解码驱动 `job+0xA0` 恒 0、codec 状态空转；真实喂数点 `0x5889E8:0x588AB4 → 0x54B310 → 0x54B358` 整轮 0 次（C-099～C-105）。
3. start 链：分发索引 = `a1×4`，start(0x10) 应来自 0x597EA4；其上层 0x580958/0x5806B8 的开关 `[0x7B4A08]` 虽被置 1/2，但消费入口 0x5806F0/0x580720 在产物里不可达（C-108～C-112）。
4. 判定：`[0x7B4A08]` 计数路径是死分支，与 OP 无关（C-115），该方向已停止。

## 关键否证（勿重试）

- C-090 位置注入：`exp` 涨但 `qA1` 恒 0，注入点无效。
- C-097 HLE 音频消费补账：数值生效但不解冻，音频 1.7s、画面更差。
- C-113/C-114 HLE 代消费 start：重入 0x580368 对象错误，guest 跳 0x8 退出。
- C-006/C-007 旧补丁（disp-force、FORCE_WAKE、RAW8、出帧等待等）均不解冻。
- C-089 影片音频不经 libsd 块传输，`Audio.cpp` 记账不是落点。

## 下一步

1. 方案 A（C-157）已闭环：auto-only 产物 `2026-12-10_2137` 用户跑机确认到达同一新基线（坏 3D + 2D 对话首句循环），无新 `missing-target`；手工 1838 行已删（备份 `/tmp/p3fes.toml.bak-2134`），`output` 指向 2137。
2. 已暂停：首句语音循环（C-166～C-189，C-190 记录暂停点）。恢复时先跑 `[evtctx]` 判“表 `[0x95D624]` 未装载”还是“键不匹配”。
3. 当前：用可进 3D 场景的存档启动，先修 3D 画面；运行时内存卡桩见 `work/ps2x/ps2xRuntime/src/lib/Kernel/Stubs/MemoryCard.cpp`（`PS2X_MC0`）。
4. 原记录：首句语音循环（C-166/C-169/C-174）。已确认：node 状态 14 每帧等 `0x195600([node+0x3C])!=1`（EventViewer 离链，C-171）；viewer 每次重建都会把 `[scene+0x960]=1`、mesno=0（C-174）；状态 16 后走 `0x36ECC0→0x36EC20(拆 viewer)→0x36E590(续跑)`（C-173）；上层 `[evtbuild]` 每轮带不同 `a3` 重建（C-175）。待验证：状态 16 之后实际走哪条链、task proc `[h+0x34]` 何时被重新装回 `0x1B9620`（已加 `[evtchain]`/`p34` 探针）。3D 画面损坏单独排队。
3. 已验证（C-153）：`0x5016C0` 已入表，OP 播完能进标题，不再 `missing-target 0x5016c0`。
4. 回归：`PS2X_MOVIE_QALIGN=0` 复验，若闸门自然打开则删除托底补丁（`MPEG.cpp:2646-2671`、`:7942-7958`）。
5. 开关现状：`PS2X_MOVIE_CLOCK_EXP=1`、`PS2X_MOVIE_QALIGN=1`、`PS2X_IPUCAP=0`、`PS2X_IPUDMA=1`、`RUN_SECONDS=1800`。

## 冷启动验收（待做）

- [ ] 用全新会话仅凭 `AGENTS.md` 跑完一轮：读文档 → 归因 → 改代码 → 给命令 → 记录；按实际卡点再修规范。

## 已完成（基础设施）

- 冻结 legacy 代码与唯一现存产物；产物版本化（`out/<tag>/` + MANIFEST）。
- 上游更新检查、分层规则与固定命令（`docs/PIPELINE.md`）。
- 改动分类参考（`docs/LEGACY-CLASSIFICATION.md`）与记录规范（`docs/RECORDING.md`）。
