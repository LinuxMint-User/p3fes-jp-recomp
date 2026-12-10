# 当前状态

> 最后更新：2026-12-10 19:56 CST（改本页前用 `date` 核对）。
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
| OP | 基线冻结在 `served=3`；`PS2X_MOVIE_CLOCK_EXP=1` 可推到 25 帧，`+PS2X_MOVIE_QALIGN=1` 到 26 帧后停。停帧根因链已闭环（C-147）：就绪判定恒 0 ← guest 输入队列 qc=2 ← qc 只减不增（记账延迟一拍 + 追加停止）← 协程 resume 停在 31 次 ← BS 环索引不再前进 |
| 3D | 未到达 |

## 当前主线（A 方案：HLE 从 guest BS 页解码）

1. 架构判定（C-146/C-147）：`0x501708` 只是 guest ELF 的导入桩，libmpeg/IOP MPEG 模块从未加载；guest 无解码器；IPU 区间全程 27 次写且全为 CHCR=0，无 CMD/CTRL/FIFO 写入。→ 不能“让 guest 自己解”，B 路线不可行。
2. 数据边界（C-144）：压缩数据在 BS 对象 `mpegAddr+0x48`（`core+0x1198`）——+0 基址、+8 页容量、+0xC 尾页、+0x10 排队页、+0x14 页内余量、+0x18 容量字节；`core=mpegAddr-0x1150`，ring=`core+0x1128`=`mpegAddr-0x28`。
3. HLE 旧偏移 `mpegAddr+0x1128` 读到的是无关字段（恒 3），需全部改到 `mpegAddr-0x28`。
4. 目标：GetPicture 数据源从“私有 pssBuffer / 另读文件”换成 BS 页；出图后只清 `ring+0x18`，**不写 `ring+0xC`**（`0x596300` 已 -1）；同时删除 QALIGN 托底。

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

1. 只读探针：确认 `0x5950A8` 每次调用是否推进 BS 游标（`+0xC/+0x10/+0x14`），决定 A 方案能否直接落地。
2. 改 `sceMpegGetPicture` 数据源为 BS 页（带开关，默认关，做 A/B 对比）。
3. 改完删除 `PS2X_MOVIE_QALIGN` 托底（`MPEG.cpp:2646-2671`、`:7942-7958`），回归 26 帧基线。
4. 开关现状：`PS2X_MOVIE_CLOCK_EXP=1`、`PS2X_MOVIE_QALIGN=1`、`PS2X_IPUCAP=1` 均为实验项，基线对照时全部置 0。

## 冷启动验收（待做）

- [ ] 用全新会话仅凭 `AGENTS.md` 跑完一轮：读文档 → 归因 → 改代码 → 给命令 → 记录；按实际卡点再修规范。

## 已完成（基础设施）

- 冻结 legacy 代码与唯一现存产物；产物版本化（`out/<tag>/` + MANIFEST）。
- 上游更新检查、分层规则与固定命令（`docs/PIPELINE.md`）。
- 改动分类参考（`docs/LEGACY-CLASSIFICATION.md`）与记录规范（`docs/RECORDING.md`）。
