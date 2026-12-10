# 当前状态

> 最后更新：2026-12-10 14:10 CST（改本页前用 `date` 核对）。
> 现行结论以 `docs/DECISIONS.md` 的 `active` 行为准；本页只做索引，不写历史。
> 记录方式见 `docs/RECORDING.md`。

## 分支与产物

- 默认分支：`main`（新克隆直接检出）；旧线：`legacy/route-b`（已推送），标签 `archive/2026-12-08`（已推送）。
- 远端：<https://github.com/LinuxMint-User/p3fes-jp-recomp>（public，整体 GPL-3.0；PDF 与 `work/game` 不入库）。
- 转译产物：`work/recomp/out/2026-12-08_2210/`（本地归档、不入库，只读，含配置与清单），`work/recomp/output` 指向它。
- 上游工具：`work/ps2x`（ran-j/PS2Recomp 快照 `f891b34`），见 `work/ps2x/UPSTREAM.md`。

## 里程碑

| 阶段 | 状态 |
|---|---|
| 启动 | 通过 |
| 标题 | 通过 |
| OP | 冻结在 `served=3`：位置=`sum/2`（C-094）→ 运行期无生产/消费者（C-096）→ 解码驱动 `job+0xA0` 恒 0（C-099/C-104）→ 喂数入口 0x54B310 0 次（C-105）→ start 链 0x597DE8 未调（C-109）→ 计数路径判死（C-115） |
| 3D | 未到达 |

## 当前主线（OP 供给链）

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

1. run.env 已回滚（`PS2X_MOVIE_START_CONSUME=0`），基线恢复（14:06 轮 exit 124、`served=3`）。
2. 候选：静态查视频包发布者 0x5634D0 的上游，确认 3 帧后为何不再投递（CD 仍在读、ring 已空）。
3. 备选：墙钟兜底（C-092）先推进 OP 之后流程。

## 冷启动验收（待做）

- [ ] 用全新会话仅凭 `AGENTS.md` 跑完一轮：读文档 → 归因 → 改代码 → 给命令 → 记录；按实际卡点再修规范。

## 已完成（基础设施）

- 冻结 legacy 代码与唯一现存产物；产物版本化（`out/<tag>/` + MANIFEST）。
- 上游更新检查、分层规则与固定命令（`docs/PIPELINE.md`）。
- 改动分类参考（`docs/LEGACY-CLASSIFICATION.md`）与记录规范（`docs/RECORDING.md`）。
