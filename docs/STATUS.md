# 当前状态

> 最后更新：2026-12-09 16:53 CST（改本页前用 `date` 核对）。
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
| 启动 | legacy 通过（C-001）；`main` 未回归 |
| 标题 | legacy 通过；`main` 未回归 |
| OP | 约 4 帧后冻结（C-003） |
| 3D | 未到达 |

## 活跃结论（详情见 DECISIONS）

- C-001 启动问题在 legacy 已解决
- C-002 旧产物依赖偶然释放路径
- C-003 新产物 OP 4 帧冻结
- C-004 释放链与 `0x48==4` 条件
- C-005 `0x48` 写入者未找到
- C-008 钩子计数不可作进展指标
- C-009 整包重生成改变入口边界
- C-010 旧产物已丢失、无法 diff
- C-011 音频环补账需重评
- C-012 OP 冻结归因未决
- C-013 发行：用户本地生成 VPK
- C-014 运行时直读 ISO
- C-015 正式平台 Vita es2

## 待验证

- C-005 / C-012：`[0x19CAD60+0x48]` 是否有写入者；有 → 层 2，没有 → 层 1。

## 下一步

1. 确认 `0x48` 写入者，完成 OP 冻结归因。
2. 按 `docs/LEGACY-CLASSIFICATION.md` 评估 runtime，保留 A 类。
3. 用 `tools/recompile.sh` 生成新产物并过闸门。
4. 里程碑回归：启动 → 标题 → OP → 3D，记录首个失败点。
5. 实现运行时 ISO9660/CVM 直读（C-014）。
6. Vita es2 冒烟：用现有产物走通 VPK 构建与启动（C-013/C-015）。

## 冷启动验收（待做）

- [ ] 用全新会话仅凭 `AGENTS.md` 跑完一轮：读文档 → 归因 → 改代码 → 给命令 → 记录；按实际卡点再修规范。

## 已完成（基础设施）

- 冻结 legacy 代码与唯一现存产物；产物版本化（`out/<tag>/` + MANIFEST）。
- 上游更新检查、分层规则与固定命令（`docs/PIPELINE.md`）。
- 改动分类参考（`docs/LEGACY-CLASSIFICATION.md`）与记录规范（`docs/RECORDING.md`）。
