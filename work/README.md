# work

`work/` 放**本地中间产物与参考资料**。除 `ps2x/`（上游快照）、`recomp/` 的配置与清单、本 README 外，其余都不入库。

## 目录

| 目录 | 内容 | 入库 |
|---|---|---|
| `ps2x/` | PS2Recomp 上游快照 + 本地补丁 | 是 |
| `ps2x-build/` | gl33 桌面构建目录 | 否 |
| `ps2x-build-es2/` | es2 构建目录；旧二进制作开发机行为参照（不入库） | 否 |
| `recomp/` | `p3fes.toml`、`out/<tag>/` 产物归档、`manifests/` | 配置与清单是，产物否 |
| `jp/` | 日版 ELF / `SYSTEM.CNF`，`recompile.sh` 的输入 | 否 |
| `extracted/` | 汉化版 ISO 解包出的 CVM/ELF | 否 |
| `assets/` | CVM 解包资源（BGM 等，`ps2_audio` 使用） | 否 |
| `game/` | 运行时工作目录：符号链接、记忆卡、日志 | 否 |
| `deps/` | 离线构建依赖（raylib、ELFIO） | 否 |
| `ref/` | PCSX2 2.8.2 全量源码（对照用；新环境需自行准备并确认版本） | 否 |

## 从零重建

按顺序执行；命令中的 ISO 文件名取自 `roms/`。需要 `bash` 和 `7z`（p7zip）；ISO 也可用 `bsdtar` 解包，CVM 目前依赖 `7z`。

```bash
# 0) 上游快照：按 work/ps2x/UPSTREAM.md 回放补丁，不要直接 clone 覆盖
# 1) 依赖（联网一次）
git clone --depth 1 --branch 5.5 https://github.com/raysan5/raylib.git work/deps/raylib-src
git clone --depth 1 --branch Release_3.12 https://github.com/serge1/ELFIO.git work/deps/elfio-src

# 2) 日版 ISO → work/jp（转译输入）
7z x 'roms/Persona 3 - Fes [NTSC-J] [SLPM-66690].iso' -owork/jp SLPM_666.90 SYSTEM.CNF

# 3) 汉化版 ISO → work/extracted（开发机素材来源；公开构建器改用户自己的 ISO）
7z x 'roms/女神异闻录3FES[v1.02][简][杰克霜精汉化组].iso' -owork/extracted

# 4) CVM → work/assets（7z 会自动识别 CVM 内 +0x1800 的 ISO9660）
7z x work/extracted/bgm.cvm  -owork/assets/bgm
7z x work/extracted/btl.cvm  -owork/assets/btl
7z x work/extracted/data.cvm -owork/assets/data

# 5) 运行时目录 work/game：符号链接
cd work/game
ln -sf ../extracted/SLPM_666.90 ../extracted/SYSTEM.CNF .
for n in bgm btl data; do
    ln -sf ../extracted/$n.cvm "$n.cvm"
    ln -sf ../extracted/$n.cvm "${n^^}.CVM"
done
mkdir -p LIB31
for f in ../extracted/lib31/*.irx ../extracted/lib31/*.img; do
    b=$(basename "$f")
    ln -sf "../../extracted/lib31/$b" "LIB31/$b"
    ln -sf "../../extracted/lib31/$b" "LIB31/${b^^}"
done
cd ../../..

# 6) 转译（首次会自动构建 ps2_recomp）
bash tools/recompile.sh
ln -sfn out/<tag> work/recomp/output
bash tools/gate_translation.sh <tag>

# 7) 构建运行时
bash tools/build.sh gl33

# 8) 运行（记忆卡缺失时自动创建 8MB）
bash tools/run.sh gl33 --env
```

说明：

- `jp/SLPM_666.90`（sha256 `1f27e6e3…`）与 `extracted/SLPM_666.90`（`28c1397d…`）**不是同一个文件**：前者来自日版原盘，后者来自汉化版。`recompile.sh` 用 `jp/`，运行时资源用 `extracted/`。
- 这是开发机布局；公开构建器只解用户自备的那一份 ISO，不需要汉化版。
- `work/game/LIB31` 全为指向 `extracted/lib31` 的符号链接，大小写各一份；HLE 路线不真正加载 IRX，但保留原布局。
- `assets` 中 `data/SOUND/SPU` 是 BGM 所需的最小集合（见 `ps2_audio.cpp` 的搜索根）。

## 已知限制与已清理项

- `ref/pcsx2/` 是开发机的 2.8.2 快照，没有 `.git` 和 commit 记录。新环境使用前先确认是否已有 PCSX2 源码及其版本，尽量与 2.8.2 对齐；有了再按需要比对，不要假定它一定存在。
- 以下历史残留已确认不需要并删除：`ref/op_clips/`（6 个片头 mp4）、`ghidra_export/functions.csv`、`ghidra_proj/`、`diag/texdump/`、`extracted/lib31/*.asm`。
- 若以后要片头片段：从 `assets/data/SFD` 重新导出，没有精确剪辑点。
- 若以后要函数表：用 Ghidra + `ps2xRecomp/tools/ghidra/ExportPS2Functions.java` 重新导出，输出格式可能与旧文件不同。

## 注意

- 新检出的 `work/game/` 符号链接是断的，属正常；按“从零重建”生成 `extracted/` 后恢复。
- 不要提交 ISO、ELF、CVM、影片片段或生成代码；`roms/` 只放权威镜像/固件。
- `work/game/ps2_log.txt` 是运行日志，可能长到几百 MB；分析完按需删除。
- 产物版本只增不改：`work/recomp/out/<tag>/` 不覆盖，切换用 `work/recomp/output` 符号链接。
