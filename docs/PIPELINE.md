# 项目流水线（路线 B：静态重编译 + 自研运行时）

## 0. 目录约定

- `roms/`：固定的只读原始资源（游戏 ISO、BIOS），不入库，说明见 `roms/README.md`。
- `work/`：可重建的中间产物（解包、资源、依赖、构建目录、转译产物）；从零重建步骤见 `work/README.md`。
- 判断标准：不参与构建与运行、且长期不变的资源放 `roms/`；其余放 `work/`。

## 1. 分层规则

| 层 | 范围 | 允许的修法 |
|---|---|---|
| 层 1 转译 | 游戏 ELF → C++：函数入口、延迟槽、数据区、虚表入口 | 改 `work/recomp/p3fes.toml` 或 `work/ps2x/ps2xRecomp`、`ps2xAnalyzer`，重新生成产物 |
| 层 2 宿主 | 硬件/系统服务：CD、GS、DMA、音频、MPEG、定时、调度 | 改 `work/ps2x/ps2xRuntime` 等 HLE 层 |

**禁止**在层 2 给层 1 的缺陷打补丁。历史补丁若在为新产物兜底，必须标记、加开关、重生成后重新评估。

## 2. 产物版本

- 每版生成到 `work/recomp/out/<tag>/`，**永不覆盖**。
- 版本目录自带 `p3fes.toml`、`MANIFEST.txt`、`MANIFEST.sha256`（配置/工具/ELF 指纹 + 全文件哈希）。
- `work/recomp/output` 是指向当前版本的符号链接；构建只通过它读取。
- 切换版本：`ln -sfn out/<tag> work/recomp/output`。

## 3. 固定命令

```bash
# 1) 查上游更新（只报告，不合并）
bash tools/sync_upstream.sh

# 2) 生成新版本（首次会自动构建 ps2_recomp）
bash tools/recompile.sh [tag]   # tag 缺省为当前时间

# 3) 静态闸门
bash tools/gate_translation.sh <tag>

# 4) 构建（用户执行）
bash tools/build.sh gl33

# 5) 运行（用户执行）
bash tools/run.sh gl33 --env
```

## 4. 闸门

1. **转译完整性（静态）**：清单校验、调用目标覆盖（被调用的 `sub_XXXX` 必须有定义）、跳过函数统计。
2. **里程碑回归**：启动 → 标题 → OP → 3D，按顺序过，记录**首个失败点**。
3. **归因**：先判定层 1 / 层 2，再动代码；未归因不写补丁。

## 5. 产物版本（本地归档）

- `2026-12-10_2137`：当前产物（auto-only，`auto_entry_scan` 自动登记数据段指针表入口），`work/recomp/output` 指向它。
- `2026-12-10_2110`：手工 1838 项入口的对照版；生成文件与 2137 逐字节一致（仅 `p3fes.toml` 不同）。
- `2026-12-08_2210`：路线 B legacy 最后一版（OP 约 4 帧冻结），用于 diff 对照。

## 6. 工具链（参考开发环境，非通用规则）

- Ghidra：`tools/toolchain/ghidra_11.4.1_PUBLIC/`（参考版本 11.4.1；该目录被 gitignore，其他环境需自备）。MIPS 反汇编以它为准。
- objdump：参考开发机的 `/usr/bin/objdump` 不识别 MIPS（`objdump -i | grep -i mips` 为空）；其他环境先这样检查。
- 工具重建：`bash tools/fetch_tools.sh`；版本与用途见 `tools/README.md`。
- Java：Ghidra 的 `analyzeHeadless` 需要 `JAVA_HOME` 指向 `tools/toolchain/jdk-21.0.13+9`。
- 下载：参考开发环境提供 gopeed MCP（`create_task`、`get_download_speed` 等）；大文件可先测速，比 `curl` 快则用 MCP，不可用或更慢则回退命令行。

## 7. 发行模型

- 发布物：转译器 + 运行时源码 + 一键构建工具；不含 ISO、资源、转译产物或成品 VPK。
- 用户流程：本地工具读自备 ISO → 只取 ELF 转译 → 交叉编译出 VPK → 安装 VPK、把 ISO 拷到 Vita → 运行时直读 ISO。
- 运行时首版必须实现 ISO9660 + CVM 读取；构建器不负责解包资源。
- 记忆卡缺失时，运行时创建 PCSX2 兼容的 8 MB 镜像。
- 细节见 `docs/DECISIONS.md` C-013～C-015。
