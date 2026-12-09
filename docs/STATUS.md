# 当前状态

## 分支与存档

- 工作分支：`restart`（从 legacy 线重新开始，基础设施保留）
- 旧线：`legacy/route-b`，标签 `archive/2026-12-08`
- 转译产物：`work/recomp/out/2026-12-08_2210/`（只读，含配置与清单），
  `work/recomp/output` 指向它
- 上游工具：`work/ps2x`（ran-j/PS2Recomp 快照），见 `work/ps2x/UPSTREAM.md`

## 已完成

- [x] 冻结 legacy 代码与唯一一份现存转译产物
- [x] 产物版本化（`out/<tag>/` + MANIFEST）
- [x] 上游更新检查脚本
- [x] 分层规则与固定命令（`docs/PIPELINE.md`）
- [x] legacy 改动分类参考（`docs/LEGACY-CLASSIFICATION.md`，未逐行复核）

## 待办

- [ ] 按分类清单评估 runtime：保留 A，逐项复核 B（清单见 `docs/LEGACY-CLASSIFICATION.md`）
- [ ] 按分类清理 runtime，只保留 A 类
- [ ] 用 `tools/recompile.sh` 生成第一版新产物并过闸门
- [ ] 里程碑回归：启动 → 标题 → OP → 3D

## 未决问题

- OP 冻结的归因：`[0x19CAD60+0x48]` 在生成代码里是否有写入者。
  有 → 层 2（调度/服务未跑到）；没有 → 层 1（入口仍缺，回 recompiler/配置）。
