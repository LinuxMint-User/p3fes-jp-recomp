# Persona 3 FES（日版 `SLPM-66690`）静态重编译移植

> **Route B**: static recompilation of the game's MIPS R5900 code to C++, running on a hand-written HLE runtime — no full PS2 emulator.
>
> 把 MIPS 代码静态翻译成 C++，再由自研运行时补齐硬件/系统服务（GS、音频、CD、MPEG、IOP、调度）。开发中，**尚不可玩**。

> [!IMPORTANT]
> 本仓库**不含游戏数据**：没有 ISO、ELF、IRX、CVM，也没有由它们生成的 C++。
> 你需要自备日版 *Persona 3 FES*（`SLPM-66690`）；构建工具只从中读取 ELF，运行时直接读取 ISO 资源。

## 现状

- 已打通：启动 → 标题 → OP 完整播放 → 新游戏 → 3D 界面（画面损坏）。
- 当前卡点：2D 对话显示第一句后语音/动画无限循环；3D 画面损坏待单独归因。
- 未验证：战斗、存档流程、PS Vita。
- 平台：桌面 `gl33` 仅用于调试；正式发布平台为 PSV（`es2`/PVR 后端）。
- 最新结论与归因进度见 [`docs/STATUS.md`](docs/STATUS.md)、[`docs/DECISIONS.md`](docs/DECISIONS.md)。

## 项目历史

- 2026-11-15 起步：先试路线 A（IOP 层设备模拟），11-16 归档；随后转向路线 B（静态重编译 + HLE 运行时）。
- 2026-11-15 ～ 12-07：路线 B 开发到可过启动、标题并播放 OP，最后停在 OP 约 4 帧冻结。
- 2026-12-08：冻结旧线为 `legacy/route-b`，打标签 `archive/2026-12-08`。
- 2026-12-09：在清理后的 `main` 上重启，目标是把转译边界与运行时职责重新划清。
- 2026-12-10：OP 完整播放；补数据段函数指针表入口后，新游戏可进入 3D 界面（画面损坏），2D 对话首句循环。
- 细节见 [`docs/legacy/`](docs/legacy/README.md) 与 [`docs/DECISIONS.md`](docs/DECISIONS.md)。

## 发行形态（计划）

发布物只包含**脚手架**：转译器、运行时源码和一键构建工具（Docker）。仓库与 release **不含 ISO、游戏资源或成品 VPK**。

用户流程：

1. 在 PC 上运行构建工具，选择自己合法持有的日版 ISO；
2. 工具只读取 ELF 完成转译与交叉编译，输出 VPK（留在本地）；
3. 安装 VPK，把同一个 ISO 放到 Vita 指定目录；
4. 运行时直接读取 ISO 资源；没有存档时自动创建 PCSX2 兼容的 8 MB 记忆卡。

不同 ISO 版本或汉化补丁生成的 VPK 不通用，因此不提供预编译成品。

## 原理

```text
SLPM_666.90 ──► ps2_recomp ──► C++（每个函数/入口一个 .cpp）
                                      │
               ps2xRuntime（HLE）─────┼──► ps2EntryRunner
               EE 内核 · GS · 音频 · CD · MPEG · IOP · 输入
```

转译产物直接执行游戏逻辑；运行时负责平台能力，不做逐周期 CPU 模拟。

## 你需要

- Linux x86_64、CMake、Ninja、支持 C++20 的编译器、OpenGL 3.3、FFmpeg 开发库。
- 公开流程只需要你自己的一份日版 ISO；开发机的 `extracted/` 另用汉化版做对照，不是必需。
- 开发机按 [`work/README.md`](work/README.md) 的步骤准备：
  - `work/jp/SLPM_666.90`：转译输入（日版原盘）；
  - `work/extracted/`：`SLPM_666.90`、`SYSTEM.CNF`、`data.cvm`、`btl.cvm`、`bgm.cvm`、`lib31/`（开发机用汉化版；公开构建器改用户自己的 ISO）；
  - `work/game/`：符号链接到上述文件，记忆卡首次运行时自动创建。
- 开发机布局中 `jp/` 与 `extracted/` 的 ELF 不同（日版 vs 汉化版）：转译用 `jp/`，资源用 `extracted/`，不要混用；公开构建器只处理用户自己的那一份 ISO。
- 构建依赖 `work/deps`：按 `work/README.md` 的两条 `git clone` 准备。
- 运行**不需要 BIOS**；`roms/` 里的 BIOS 仅用于 PCSX2 对照分析。

## 开发者构建（桌面调试）

> 用户侧的一键构建工具尚未实现；本节只用于开发机上的调试。

```bash
# 1) 生成一版转译产物（仅首次或改转译配置时需要；tag 缺省为当前时间）
bash tools/recompile.sh
ln -sfn out/<tag> work/recomp/output

# 2) 构建运行时
bash tools/build.sh gl33

# 3) 运行（日志同时写入 /tmp/run_user.log）
bash tools/run.sh gl33 --env
```

本地归档在 `work/recomp/out/2026-12-10_2137/`（auto-only，只读、**不入库**），`work/recomp/output` 指向它；新克隆没有转译产物，必须先执行第 1 步。

## 目录

| 路径 | 内容 |
|---|---|
| `roms/` | 自备的 ISO / BIOS，只读，不入库 |
| `videos/` | 参照录像（含游戏画面，不入库） |
| `work/` | 可重建中间产物：解包、资源、依赖、构建目录、转译产物 |
| `tools/` | 重编译、构建、运行、闸门与上游检查脚本 |
| `docs/` | 状态、流水线、结论台账、记录规范与硬件资料 |

## 文档

| 文档 | 内容 |
|---|---|
| [`docs/README.md`](docs/README.md) | 文档索引与分类 |
| [`docs/STATUS.md`](docs/STATUS.md) | 当前进度与下一步 |
| [`docs/DECISIONS.md`](docs/DECISIONS.md) | 结论台账（只认 `active`） |
| [`docs/PIPELINE.md`](docs/PIPELINE.md) | 分层规则、产物版本、固定命令、闸门 |
| [`AGENTS.md`](AGENTS.md) | 给 AI/协作者的工作规范 |
| [`docs/legacy/路线B-大纲.md`](docs/legacy/路线B-大纲.md) | 路线定义与历史实验（冻结） |
| [`docs/legacy/`](docs/legacy/README.md) | 历史文档索引（路线 A、路线 B 实验） |

## 许可与来源

- 本仓库不含任何游戏数据；请使用自己合法持有的光盘镜像，不要提交或分发游戏文件。
- 发布物不含成品 VPK；转译代码只在用户本地生成，不应回传或公开。
- 由游戏 ELF 生成的 C++ 属于游戏的衍生作品，不应提交到仓库或随二进制分发。
- 仓库整体以 **GPL-3.0** 发布，见 [`LICENSE`](LICENSE)；`work/ps2x/` 是 [PS2Recomp](https://github.com/ran-j/PS2Recomp) 的源码快照，保持同一许可。
- `docs/ps2-hw/` 中的索尼官方手册 PDF 因版权原因不入库，按该目录 `SOURCES.txt` 的链接自行下载。
- 参考与依赖：PS2Recomp、PCSX2 2.8.2（行为对照，源码需自行准备）、FFmpeg、Ghidra、raylib。

## 状态说明

个人研究项目，暂无发布版本，不承诺支持。欢迎 issue 讨论，但请先读 `docs/STATUS.md` 与 `docs/DECISIONS.md`。
