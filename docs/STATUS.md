# 当前状态

> 最后更新：2026-12-10 20:05 CST（改本页前用 `date` 核对）。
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
| OP | 基线冻结在 `served=3`；`PS2X_MOVIE_CLOCK_EXP=1` 可推到 25 帧，`+PS2X_MOVIE_QALIGN=1` 到 26 帧后停。停帧根因已定位（C-150）：`0x5950A8` 依赖 DMA 的 MADR 推进来计算消费，而 runtime 对 `0x1000B400` 通道无搬运、MADR 不前进 → 消费页号恒 0 → BS 队列填满 → 待解单元饿死 |
| 3D | 未到达 |

## 当前主线（补 DMA 完成语义，让 guest 自己的消费记账转起来）

1. 架构判定（C-146/C-147）：`0x501708` 只是 guest ELF 的导入桩，libmpeg/IOP MPEG 模块从未加载；guest 无解码器；IPU 区间全程 27 次写且全为 CHCR=0，无 CMD/CTRL/FIFO 写入。→ B 路线不可行。
2. 字段语义（C-150 事实）：BS 对象 `mpegAddr+0x48`：`+0x0C`=消费页号 C、`+0x10`=已产未消费整页数 N、`+0x14`=页内写偏移 O、`+0x18`=环字节数（P<<11）、`+0x48`=累计产出字节；写指针=`((C+N)<<11)+O`，空闲=`((P−N)<<11)−0x1000−O`。
3. 根因（C-150）：`0x5950A8` 读 DMA 通道当前 `MADR` 换算消费页 `p`，算 `a0=(p+P−C)%P` 后再写 C/N。runtime 对 `0x1000B400` 无搬运、`MADR` 不前进 → `p≡C` → `a0=0` → 永不消费（实测 `bsC` 恒 0、`bs10` 0x74→0xfd）。
4. 修法：补该通道的“DMA 完成”硬件语义（按 tag 累加字节推进 `MADR`、置 `D_STAT`、清 BUSY），**不改 guest 记账字段**；这正是 legacy `RING_CONSUME` 三次失败的教训（C-149）。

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

1. 实现 `0x1000B400` 通道的 DMA 完成语义：链模式按 tag 累加 `qwc`（0x80 qword = 0x800 字节/页），完成时 `MADR += 总字节`、置 `D_STAT`、清 BUSY/CIP；带开关，默认关。
2. 首轮只验证硬件语义：`[ipudma]` 打印每次推进量与 `bsC/bs10`，确认 `bsC` 开始前进、`bs10` 回落、`bs14` 回绕正确。
3. 验证通过后，再评估是否把解码数据源切到 guest 页（可选）；不切也能让 guest 播放器继续步进。
4. 回归：`PS2X_MOVIE_QALIGN` 置 0 复验，若闸门自然打开则删除托底补丁（`MPEG.cpp:2646-2671`、`:7942-7958`）。
5. 开关现状：`PS2X_MOVIE_CLOCK_EXP=1`、`PS2X_MOVIE_QALIGN=1`、`PS2X_IPUCAP=0`。

## 冷启动验收（待做）

- [ ] 用全新会话仅凭 `AGENTS.md` 跑完一轮：读文档 → 归因 → 改代码 → 给命令 → 记录；按实际卡点再修规范。

## 已完成（基础设施）

- 冻结 legacy 代码与唯一现存产物；产物版本化（`out/<tag>/` + MANIFEST）。
- 上游更新检查、分层规则与固定命令（`docs/PIPELINE.md`）。
- 改动分类参考（`docs/LEGACY-CLASSIFICATION.md`）与记录规范（`docs/RECORDING.md`）。
