# toolchain

这里放**不入库**的第三方工具二进制/运行时；项目自己的脚本在 `tools/` 上层，不在本目录。

## 当前版本

| 目录 | 版本 | 大小 | 用途 |
|---|---|---|---|
| `ghidra_11.4.1_PUBLIC/` | Ghidra 11.4.1 | 758M | MIPS 反汇编/反编译对照（归因第③条） |
| `jdk-21.0.13+9/` | Temurin JDK 21.0.13+9 | 347M | 运行 Ghidra |

目录名必须保持上表写法；`tools/fetch_tools.sh`、`AGENTS.md`、`docs/PIPELINE.md` 都按这个名字引用。

## 怎么拉取

```bash
bash tools/fetch_tools.sh
```

脚本会跳过已存在的目录，只补缺失的。也可以手动下载后解压到本目录：

- Ghidra：<https://github.com/NationalSecurityAgency/ghidra/releases/tag/Ghidra_11.4.1_build>（取 `*_PUBLIC_*.zip`）
- JDK：<https://adoptium.net/temurin/releases/?version=21>（Linux x64，Temurin 21.0.13+9）

Ghidra 运行时需要把 `JAVA_HOME` 指向 `jdk-21.0.13+9/`。

## 为什么只有 README 入库

两个工具共约 1.1G，属于可按版本重新获取的第三方发行物；提交进 git 会让每个克隆永久携带这段历史。仓库只固定版本号和拉取方式。本目录的 `.gitignore` 规则是“只放行 `*.md`”。

## 升级时

1. 修改 `tools/fetch_tools.sh` 里的版本号/API 参数；
2. 更新本 README 与 `tools/README.md`、`docs/PIPELINE.md` §6 的路径/版本；
3. 删除旧目录后再跑一次 `fetch_tools.sh`。

如需更强可复现性，在脚本里给下载的压缩包加 SHA256 校验，不要把二进制入库。
