# tools

> 这里的脚本由**用户**执行；AI 只负责改代码和给命令，不构建、不运行游戏。

## 脚本

| 文件 | 用途 |
|---|---|
| `build.sh` | 构建运行时：`bash tools/build.sh gl33` 或 `es2`；`--recomp` 同时构建 `ps2_recomp` |
| `build_status.sh` | 查看最近一次构建进度（读 `/tmp/ps2x-build-*.log`） |
| `recompile.sh` | 从 `work/jp/SLPM_666.90` 转译到 `work/recomp/out/<tag>/`，不覆盖旧版；tag 缺省为当前时间；首次会自动构建 `ps2_recomp` |
| `gate_translation.sh` | 静态闸门：清单哈希 + 被调用但无定义的目标 |
| `run.sh` | 运行：`bash tools/run.sh [gl33\|es2] [--env]`；`--env` 加载 `run.env` |
| `run.env` | 调试用环境变量（配合 `run.sh --env`） |
| `sync_upstream.sh` | 只读查询上游新提交，不自动合并 |
| `fetch_tools.sh` | 拉取 `toolchain/` 下不入库的 Ghidra / JDK |

## 不追踪的第三方工具（`toolchain/`）

| 目录 | 版本 | 大小 | 用途 |
|---|---|---|---|
| `toolchain/ghidra_11.4.1_PUBLIC/` | Ghidra 11.4.1 | 758M | 反汇编/反编译对照（归因第③条） |
| `toolchain/jdk-21.0.13+9/` | Temurin 21.0.13+9 | 347M | 运行 Ghidra |

- **不入库原因**：共约 1.1G，属于可重新获取的第三方二进制。
- **重建方式**：`bash tools/fetch_tools.sh`（需联网），或从各自发布页手动下载：
  - Ghidra: <https://github.com/NationalSecurityAgency/ghidra/releases/tag/Ghidra_11.4.1_build>
  - JDK: <https://adoptium.net/temurin/releases/?version=21>
- Ghidra 需要 `JAVA_HOME` 指向 `toolchain/jdk-21.0.13+9`；参考路径见 `docs/PIPELINE.md` §6。
