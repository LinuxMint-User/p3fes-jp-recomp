# tools

> 这里的脚本由**用户**执行；AI 只负责改代码和给命令，不构建、不运行游戏。

## 脚本

| 文件 | 用途 |
|---|---|
| `build.sh` | 构建运行时：`bash tools/build.sh gl33` 或 `es2` |
| `build_status.sh` | 查看最近一次构建进度（读 `/tmp/ps2x-build-*.log`） |
| `recompile.sh` | 从 ISO 取 ELF → 转译到 `work/recomp/out/<tag>/`，不覆盖旧版 |
| `gate_translation.sh` | 静态闸门：清单哈希 + 被调用但无定义的目标 |
| `run.sh` | 裸跑（无调试变量） |
| `run_env.sh` | 带 `run.env` 的调试运行 |
| `run.env` | 调试用环境变量（改这里，不改脚本） |
| `sync_upstream.sh` | 只读查询上游新提交，不自动合并 |

## 不追踪的第三方工具

| 目录 | 版本 | 大小 | 用途 |
|---|---|---|---|
| `ghidra_11.4.1_PUBLIC/` | Ghidra 11.4.1 | 758M | 反汇编/反编译对照（归因第③条） |
| `jdk-21.0.13+9/` | Temurin 21.0.13+9 | 347M | 运行 Ghidra |

- **不入库原因**：共约 1.1G，属于可重新获取的第三方二进制。
- **重建方式**：`bash tools/fetch_tools.sh`（需联网），或从各自发布页手动下载：
  - Ghidra: <https://github.com/NationalSecurityAgency/ghidra/releases/tag/Ghidra_11.4.1_build>
  - JDK: <https://adoptium.net/temurin/releases/?version=21>
- Ghidra 需要 `JAVA_HOME` 指向 `jdk-21.0.13+9`；本机路径见 `docs/PIPELINE.md` §6。
