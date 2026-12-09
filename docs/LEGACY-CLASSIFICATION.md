# legacy 改动分类（参考）

> 用途：干净重启时判断哪些本地改动可以搬进新线。**仅供参考，未逐行复核**。
> 分类以「文件内的 hunk」为准，不能整文件照搬；标了“次类”的说明该文件混合多种性质。

## 方法

对比范围：`git diff f891b34..legacy/route-b -- work/ps2x`（122 文件，+13366/−10305）。
`f891b34` 是 2026-11-15 导入的上游 PS2Recomp 快照。

分类图例：

- **A**：真硬件/系统服务 HLE（换任何转译产物都要保留）
- **B**：给旧转译产物兜底、或依赖旧产物偶然行为/真机特定布局的补丁
- **C**：探针/日志（不改变行为，或仅 gated 输出）
- **D**：实验开关（环境变量/临时工具）
- **T**：转译器/分析器修复（层 1）
- **S**：仅 include/构建结构调整，无行为变化

## 总体结论

1. 改动主体是 A，但 **B 大多藏在 A 类文件内部**，不是独立文件；不能按文件一刀切。
2. `ps2xIOP/**` 在净 diff 里是**整目录删除**（56 文件 / −10557 行），核心已 rename 到 `ps2xHost/**`。
3. 影片链路（`MPEG.cpp`、`EeScheduler.cpp`、`Syscalls/RPC.cpp`、`Syscalls/Thread.cpp`）是 A/B/C/D 混得最厉害的区域，也是当前 OP 冻结相关区域。

## 按模块

### 转译器（T，全部保留）

- `ps2xRecomp/src/lib/mmi_translation_helpers.cpp`
- `ps2xRecomp/src/lib/vu_translation_helpers.cpp`
- `ps2xRecomp/tools/ghidra/ExportPS2Functions.java`

### IOP / Host（主体 A）

- `ps2xHost/**`（HostServices、IopHeap、路径解析、libsd/dbcman/mcserv）：A。
- 原 `ps2xIOP/src/emulator/**`（CPU/RAM/内核/导入库/模块加载/RPC）、`devices/spu2`、`sio2`：A。
- `ps2xIOP/tests/**`：A（测试配套）。
- 例外的 B/C hunk：
  - `iop_kernel.cpp`：starveCount 饥饿补偿（B，偏离真机 thbase 语义）。
  - `iop_emulator.cpp`：`kModuleStartSettleCycles` 时序补偿（B）；`PS2X_SKIP_IRX/AUDIO`、`PS2X_MC0/1`（D）。
  - `iop_subsystem.cpp`：`handleRpc` 宿主直连并直接写 EE 地址（B，无开关）。
  - `iop_module_manager`（搬迁版）：`loadAccepted` 任意模块名都算成功（B）。
  - `criadxi.cpp`：硬编码真机句柄值（A 存疑/偏 B），未 gated 的音频探针（C）。
  - `iop_rpc.cpp`：绝对地址观察（C）。

### 影片 / MPEG（A/B/C/D 混合）

- `Stubs/MPEG.cpp`：
  - A：FFmpeg PSS 解码、ADX 音频、CD 流式喂数据。
  - B：音频环 `+0x10` 补账、回滚抑制、`0x7B4A20=1`、结束闩锁写 guest 状态。
  - C：约 2400 行 env-gated 只读探针。
  - D：`PS2X_MOVIE_*` 开关。
- `Stubs/MPEG.h`：A（`notifyMpegPssData` 增 `viaStread` 参数）。
- `Stubs/CD.cpp`：A（`sceCdStRead` 也喂 MPEG）。
- `Stubs/Helpers/Support.h`：A（ADX 头嗅探→BGM 播放；启发式，可能误判）。

### 调度 / 呈现（A 与 B 高风险）

- `Kernel/EeScheduler.cpp`：A（59.94Hz、每场 present 请求）；B（VBlank 写 `0x78268C` 闸门、删除 present barrier、去掉 `advanceIopEeCycles`）；C/D（pc-trace、`[resume]`、`PS2X_SIM_DEVICE_MS`）。
- `Syscalls/RPC.cpp`：B/D（`sceSifSendCmd` 末尾无条件把 `0x968B00` 写 1 伪造完成）。
- `Syscalls/Thread.cpp`：B（`flipLatencyHidesWake` 无条件模拟“上屏延迟一场”）。

### 音频 / SE（主体 A）

- `ps2_audio.cpp`、`ps2_audio_adx.cpp`、`ps2_se.cpp`、`Stubs/Audio.cpp`：A。
- 例外：`ps2_audio` 依赖 P3FES 固定 EE 布局（偏 B，需确认）；`Stubs/Audio.cpp` 的 `0x90F0`/SE dump 探针无开关（C）。

### GS / VU / VIF1（主体 A，含自创启发式）

- `gs_cpu_backend.cpp`、`gs_frontend.cpp`：A（alpha/COLCLAMP/PABE/CT24/纹理缓存等语义修复）；B 风险（`PS2X_GS_PREFER/FBFALLBACK/FIELD`、默认关闭的 fb 纹理失效）。
- `gs_gpu_backend.*`：D（GL/GLES2 原型，`PS2X_GS_BACKEND` 门控）。
- `ps2_vif1_interpreter.cpp`：A（UNPACK/MODE/STMASK 语义修复）。
- `vu/ps2_vu1_*`：C（诊断计数/trace）。
- `ps2_memory.cpp`、`ps2_iop_host.cpp`：C（探针/日志）。

### 头文件 / 构建 / 测试

- `include/ps2_runtime*.h`、`ps2_context.h`：A（解耦、forwardIopRpc）；`ps2_runtime.h` 夹 C。
- `include/ps2_runtime_macros.h`：T（MMI 语义修复）；末尾 2 参 `PS2_PMFHL_*` 为旧产物兼容（B，可删）。
- `include/runtime/**`：A（音频/GS/VU 接口）；`ee_scheduler.h`、`ps2_probe_stats.h` 为 C。
- `ps2xTest/**`：A（用例）；`CMakeLists.txt`、`vita/build.sh`：S/A。
- `Stubs/GS.cpp`、`Stubs/Pad.cpp`、`Syscalls/FileIO.cpp`、`Syscalls/System.cpp`、`ps2_debug_panel.cpp`：S（仅 include）。

## 最需要人工复核（按优先级）

1. `Stubs/MPEG.cpp` 的音频环补账/结束闩锁（B）：是否应改为实现真实 IOP 音频/DMA 入队服务。
2. `EeScheduler.cpp` 的 `0x78268C` 写、present barrier 删除、`advanceIopEeCycles` 删除：哪些是真机语义，哪些是旧线折中。
3. `Syscalls/RPC.cpp` 的 `0x968B00=1` 与 `Thread.cpp` 的 `flipLatencyHidesWake`：无开关地伪造硬件时序，新线应删除或替换为真实完成事件。
4. `gs_*` 的 `PS2X_GS_PREFER/FBFALLBACK/FIELD` 与 fb 纹理失效：自注“硬件没有”，逐项判 A/B。
5. `iop_subsystem.cpp` 的 `handleRpc` 宿主直连写 EE 地址：破坏 IOP/EE 隔离，搬入前必须拆。
6. `criadxi.cpp` 硬编码句柄与 `iop_rpc.cpp` 绝对地址观察：P3FES 特定 IRX 布局，偏 B/C。
7. `ps2_audio` 的 P3FES 固定 EE 布局（ADXT 槽表/句柄偏移）：确认是通用 HLE 还是游戏特化。
8. `ps2_runtime_macros.h` 的 2 参 `PS2_PMFHL_*`：重生成后若无引用则删除。
