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
| OP | 通过（C-152）：`0x1000B400` 补 DMA 完成语义后（C-151）OP2 完整播放。播完后进程自动退出，根因=尾跳 `0x5016C0` 无函数表项（C-153，层 1） |
| 3D | 未到达 |

## 当前主线（OP 已解冻；修 OP 结束后的退出）

1. 已验证（C-151）：`0x1000B400` 链模式按 tag 累加 `qwc` 推进 MADR、清 STR、置 D_STAT；`bsC` 恢复前进并回绕、`bs10` 回落、`bs14` 回绕，OP2 完整播放（C-152）。不改 guest 记账字段。
2. 播完后的自动退出（C-153，层 1）：`0x595C60` 尾跳 `0x5016C0`（`jr $ra; addiu v0,1`）无函数表项 → `missing-target` → 主循环退出。`p3fes.toml` 把 `sub_005016C0@0x005016C0` 误放在 `[performance] critical`（L7584），应移入 `entry_points`（L224）后重新生成。
3. 修好后退回 `PS2X_MOVIE_QALIGN=0` 回归，若闸门自然打开则删除托底补丁（`MPEG.cpp:2646-2671`、`:7942-7958`）。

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

1. 修退出（C-153，层 1）：把 `sub_005016C0@0x005016C0` 从 `[performance] critical` 移到 `entry_points`，重新生成产物（新 tag）并 `ln -sfn` 切换，构建后验证 OP 播完能进标题。
2. 回归：`PS2X_MOVIE_QALIGN=0` 复验，若闸门自然打开则删除托底补丁（`MPEG.cpp:2646-2671`、`:7942-7958`）。
3. 完整 OP 复跑，确认 `[ipudma]` 全程不停；进入标题/3D 后记录下一个失败点。
4. 开关现状：`PS2X_MOVIE_CLOCK_EXP=1`、`PS2X_MOVIE_QALIGN=1`、`PS2X_IPUCAP=0`、`PS2X_IPUDMA=1`、`RUN_SECONDS=1800`。

## 冷启动验收（待做）

- [ ] 用全新会话仅凭 `AGENTS.md` 跑完一轮：读文档 → 归因 → 改代码 → 给命令 → 记录；按实际卡点再修规范。

## 已完成（基础设施）

- 冻结 legacy 代码与唯一现存产物；产物版本化（`out/<tag>/` + MANIFEST）。
- 上游更新检查、分层规则与固定命令（`docs/PIPELINE.md`）。
- 改动分类参考（`docs/LEGACY-CLASSIFICATION.md`）与记录规范（`docs/RECORDING.md`）。
