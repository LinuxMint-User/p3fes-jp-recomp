# work

`work/` 放**本地中间产物与参考资料**。除 `ps2x/`（上游快照）、`recomp/` 的配置与清单外，其余都不入库。

| 目录 | 内容 | 可重建 | 入库 |
|---|---|---|---|
| `ps2x/` | PS2Recomp 上游快照 + 本地补丁 | 否（按 `UPSTREAM.md` 管理） | 是 |
| `ps2x-build/` | gl33 桌面构建目录 | 是 | 否 |
| `ps2x-build-es2/` | es2 构建目录；同时保留旧二进制作行为参照 | 是 | 否 |
| `recomp/` | `p3fes.toml`（入库）、`out/<tag>/` 产物归档、`manifests/` | 配置否，产物是 | 部分 |
| `jp/` | 日版 ELF / `SYSTEM.CNF`，`recompile.sh` 的输入 | 从 ISO 解出 | 否 |
| `extracted/` | ISO 解包出的 CVM/ELF | 从 ISO 解出 | 否 |
| `assets/` | 解包资源（BGM 等，`ps2_audio` 使用） | 从 ISO 解出 | 否 |
| `game/` | 运行时工作目录：ELF/CVM 的符号链接、记忆卡、运行日志 | 是 | 否 |
| `deps/` | 离线构建依赖（raylib 等） | 是（需网络或缓存） | 否 |
| `ref/` | 参考资料：PCSX2 全量源码、`op_clips/` 影片片段 | 是 | 否 |
| `ghidra_proj/` | Ghidra 工程 | 是 | 否 |
| `ghidra_export/` | Ghidra 导出（`functions.csv`） | 是 | 否 |
| `diag/` | 诊断导出（纹理图等），人工确认用 | 是 | 否 |

注意：

- 不要提交 ISO、ELF、CVM、影片片段或生成代码；`roms/` 只放权威镜像/固件。
- `work/game/ps2_log.txt` 是运行日志，可能长到几百 MB；分析完按需删除。
- 产物版本只增不改：`work/recomp/out/<tag>/` 不覆盖，切换用 `work/recomp/output` 符号链接。
