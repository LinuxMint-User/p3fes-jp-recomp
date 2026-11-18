# 路线 B 大纲（讨论稿）

> 状态：待讨论，未定稿。定稿前不动代码。
> 依据：`docs/可行性初步分析.md` §5 路线 B；实测数据见 §3。

## 1. 一句话定义

**自研 PS2 运行时**：游戏逻辑用静态翻译出来的 C++ 执行，平台能力（文件/图形/声音/输入/存档）全部由宿主实现，不模拟 PS2 硬件。目标平台 PSV，Linux 作为开发验证台。

和 JVM 的类比：游戏代码是字节码，运行时提供系统能力；区别是规范不存在，只能靠手册加逆向确认行为。

## 2. 与路线 A 的边界

| 删掉（A 路线的东西） | 保留 |
|---|---|
| ps2xIOP 解释器、真实 IRX 执行 | 翻译后的游戏代码（11802 个 cpp） |
| SIF/DMA 协议、DBC 通道 | EE 内存模型、缓存语义 |
| SIO2 / SIO2MAN / MC2MAN / DBCMAN | EE 内核 HLE（线程/信号量/中断/定时器） |
| 逐周期时序、硬件寄存器级保真 | GS 包解析（GIF/GS 寄存器解码） |
| 记忆卡协议、SPU2 寄存器、IPU/MPEG 硬件 | 已有资产解包工具 |

原则：**凡是游戏没有直接观察到差异的地方，一律不做**。

## 3. 现状盘点（实测）

| 项 | 数据 | 来源 |
|---|---|---|
| 可执行代码 | 0x100000–0x5A0000，约 4.6 MB MIPS | ELF 段表 |
| 函数数 | 11799 个（重编译产物 11802 个 cpp） | `work/recomp/output` |
| 生成代码 | 621 万行 | 同上 |
| 平台接口面 | 约 200 个 SDK 入口：Gs 14 / Dma 13 / Mpeg 29 / Sif 50 / Pad 30 / Cd 23 / Mc 16 / Dbc 6 / Spu 4 / Tty 4 | `p3fes.toml` stubs |
| 资产 | 12019 个文件：RMD 3234 / PM1-3 3148 / TMX 645 / ADX 601 / SFD 42 / AFS 366 / CPK 344 | `work/assets` |
| VU0 | 微内存全空 → 只用宏模式，已由重编译器的 MMI 支持覆盖 | PCSX2 存档 `vu0MicroMem.bin` |
| VU1 | 驻留 1 个 47 条指令的微程序，ELF 内 `0x50E590` 有副本 | PCSX2 存档 `vu1MicroMem.bin` + ELF 搜索 |
| IOP 模块 | 14 个：音频 9 / 输入 3 / 记忆卡 2 | 运行日志 |
| 图形 | 已有 GPU 后端（raylib/rlgl，1631 行）+ CPU 软光栅参考实现（4776 行） | `src/lib/gs/` |

结论：**接口面只有约 200 个函数**，这是"薄运行时"能成立的核心依据。

## 4. 架构

```
L1 执行层   翻译代码 + EE 内存 + 内核 HLE + VU1(CPU)
              ↑ 游戏只调 SDK 接口，不碰硬件
L2 服务层   RPC/库接口 → 宿主实现
             文件(sceCd/FIO) 图形(Gs/Gif/Dma) 输入(Pad)
             存档(Mc/Dbc)    音频(Spu/libsd)  视频(Mpeg)
L3 平台层   Linux: raylib/OpenGL      Vita: GXM(raylib 后端)
```

L2 的关键改动：现有 `sceSifCallRpc` 的目标从"真实 IOP 模块"改成**直接函数调用**，保留 API 形状（游戏代码不用改），内部换成排队 + 宿主执行。

## 5. 工作分解

| 里程碑 | 内容 | 验收标准 |
|---|---|---|
| **M0 去 IOP** | 删掉 ps2xIOP；把 RPC 目标（dbcman/libsd/padman/cdvdman/cri_adxi）换成宿主实现 | 不加载任何 IRX，游戏仍能进标题并渲染 |
| **M1 平台层闭环** | Linux 用现有 GPU 后端跑通；Vita 上出窗口、读文件、收按键（修订见 §12） | ES2 路径在 Linux 与软光栅一致；Vita 首帧仅作冒烟 |
| **M2 图形正确性** | 2D（标题/菜单）→ 3D（场景模型）；建立 PCSX2 截图对照 | 标题画面与场景画面和原版逐帧近似 |
| **M3 音频** | ADX 流 + 音序合成 + SE | BGM 与音效正确，无卡顿 |
| **M4 视频** | SFD/MPEG → 宿主解码器 | OP 完整播放 |
| **M5 存档** | 记忆卡 → 文件，格式对齐原版 | 存/读档可用，与 PCSX2 存档互通 |
| **M6 全流程** | 逐场景验证、性能调优 | 能走到第一个战斗并稳定 |

顺序理由：M0 最快证伪"能不能摆脱模拟器"；M2 是唯一没有退路的硬骨头，越早暴露越好。

### M0 实测清单（2026-11-16，跑到新游戏开头）

EE 侧真正发出的 RPC 只有 **2 个服务、9 个函数**：

| sid | 服务 | 函数号 | 收发尺寸 | 说明 |
|---|---|---|---|---|
| 0x80001300 | DBCMAN | 0x80001363 | 144/144 | 初始化/绑定 |
| 0x90000200 | CRI_ADXI（音频） | 0x2 | 16/4 | 初始化 |
| 同上 | | 0x400 / 0x403 / 0x408 / 0x409 / 0x40a / 0x40c / 0x422 | 0~16 B | 解码/播放控制 |

已注册但**未被调用**的服务：`0x8000131c/1e/1f`（MC2_S1）、`0x80000701`（LIBSD）、`0x80000100/101`（SIO2MAN/PADMAN）。
原因：手柄和光盘已经在 EE 侧 HLE 掉了，不经过 RPC。

结论：M0 的替换面 = 记忆卡 + 音频两件事，不是 14 个模块。

另发现两个 A 路线遗留问题（M0 顺手解决）：
- `sceSifBindRpc` 对 `0x90000200` 一直返回 `serv=0`，游戏重试了 108 次；宿主服务应在初始化时就注册好 SID。
- IOP 侧日志把 `0x90000200` 误标成 `cdvd`，实际是 `CRI_ADXI`（IOP pc 0x3bcc0 落在其 0x2fe00 段内）。

## 6. 待讨论的问题

1. **音频怎么落地**：cri_adxi 是 ADX 流 + SK* 音序合成。是重写一个音序器，还是把序列轨直接渲染成音频？（直接影响 M3 的规模）
2. **图形后端**：继续用 raylib（Vita 已有后端），还是直接写 GXM？raylib 的立即模式在 Vita 上性能上限多少，需要先测。
3. **VU1 到底几个程序**：需要一次运行期清单（记录 MPG 上传 + 哈希），否则 M2 的 3D 部分没法估。
4. **平台顺序**：Linux 全部做完再上 Vita，还是 M1 就把 Vita 跑通、之后两头并进？
5. **验收口径**："能通关"算完成，还是必须 30/60fps？

## 7. 风险与止损

| 风险 | 触发信号 | 应对 |
|---|---|---|
| 图形在 Vita 上性能不达标 | M2 阶段 Vita 帧率 < 20 | 改批量提交/静态缓冲，或直接写 GXM |
| 音序合成无现成方案 | M3 找不到 SK* 格式资料 | 只做 ADX 流，序列轨降级 |
| VU1 程序数量远超预期 | 清单显示几十个复杂程序 | 逐个重写，砍特效 |
| 逻辑层翻译代码本身有错 | 同一输入两平台行为不一致 | 用 PCSX2 逐帧对照定位 |
| 工程量 | — | 沿用文档 §9：最小 Demo 跑不通就止损 |

## 8. 明确不做

- PS2 硬件保真（时序、DMA 通道、寄存器副作用）
- 通用性（只跑 P3FES）
- BIOS 兼容、多游戏、存档状态机
- 版权物入库（BIOS dump / ISO / 官方 IRX 不进 git）

## 9. 移植教训：宿主“快路径”必须保留可见顺序点（2026-11-17）

**现象**：音频命令 0x90F0 全部被 IOP 丢弃，SPU2 始终没有 KON，游戏无声。

**根因**：这是一次纯时序事故，不是模块逻辑错误。
- 游戏连续调用 `sceSifLoadModule` 加载 15 个 IRX。我们走 HLE，直接读宿主文件并执行 `_start`，**期间不推进任何 IOP 周期**。
- SDRDRV 的 `_start` 只创建 RPC 循环线程；该线程要等整批模块加载完之后才有机会第一次运行。
- 它的初始化会先 `sceSifRegisterRpc`，然后**清零模块内偏移 0x14f0 的 16 项 user command 函数表**。
- SKSOUND 在加载时已把 0x90F0 的处理器（`0xd30`）写进这张表，随后被这次清零抹掉。
- 真机上加载要读光盘，IOP 仍在跑，SDR 线程在 SKSOUND 被加载前就已完成清零，注册得以保留。

**判断标准**：把真机上的依赖分两类。
1. **顺序 / 可见性依赖**（本例）：游戏只要求“A 完成后才能 B”，不要求具体耗时。移植时必须保住 happens-before，不能因为“宿主瞬时完成”就打乱顺序。
2. **真实耗时 / 速率依赖**：音频采样与包络、VSync 与逻辑帧、DMA / CD 吞吐、线程优先级饥饿等。这类只能用逻辑时间与节流去对齐趋势，不追求周期级复刻。

**工程规则**：任何“把真机阻塞操作换成宿主瞬时完成”的路径，都必须在原本会阻塞的位置主动推进调度或时间。具体实现见
`work/ps2x/ps2xIOP/src/emulator/iop_emulator.cpp` 的 `loadImage()`（该模块已在 M0 删除，
恢复方式见 §10 第 2 步）：模块加载成功后若其 start 新建了线程，补 `kModuleStartSettleCycles = 200'000` 个 IOP 周期再返回。

**后续还会遇到同样问题的地方**：CD 流式读取、ADX / SFD 解码、纹理上传、视频播放。做这些模块时先问一句“真机在这里会阻塞多久、期间谁会跑”，再决定宿主快路径要在哪里让出。

## 10. M0：去 IOP 完成（2026-11-18）

**状态：M0 已完成。** 产物不含 IOP 解释器/IRX 加载器/SIF-DMA 模拟/SPU2 模型，
所有 SIF RPC 由宿主服务应答，游戏正常进标题 → episode 界面并切换焦点。

下文的“跳过 IRX”是 2026-11-17 的中间形态，仅作历史记录；当时解释器/传输/SPU2 模型
仍随产物编译并运行，所以那一轮不能算 M0 关闭。

**历史做法（2026-11-17）**：`run_user.sh` 里 `export PS2X_SKIP_IRX=1`，所有 `sceSifLoadModule`
都直接返回成功但不加载；`sceSdRemote` 不转发到 IOP。该开关已在第 4 步删除。

**结果**：15 个 IRX 全部跳过，`DTX_Create` / `SJX_Init` 零报错，游戏正常进标题 → episode 界面并切换焦点，
和加载真实 IRX 时无可感知差异（音频除外，M0 不要求声音）。

**CRI_ADXI 宿主应答**（数值取自真实 IRX 运行的 `[sif:iopresult]`，不能随便给 0，否则 EE 侧 DTX 初始化失败）：

| 函数 | 返回 | 说明 |
|---|---|---|
| `0x2` | `0x38390` | ADXI 初始化句柄 |
| `0x400` | `0x3f290` 起 +0x14 | 通道/工作区句柄 |
| `0x408` | `0x38870` 起 +0x1c | 同上 |
| `0x422` | `0x3e750` 起 +0x30 | 同上 |
| `0x403/0x409/0x40a` | 无返回 | void |
| `0x40c` | `0` | |

**现行做法（2026-11-18）**：无 IRX，无环境开关。`sceSifLoadModule` 只登记模块名；
SIF RPC 按 SID 直接路由到宿主服务（`dbcman` / `libsd` / `criadxi` / `mcserv`）；
`sceSifAllocIopHeap` 从独立 2MB `IopHeap` 镜像分配。调试探针已清理，
只保留 `[sif:route]`（每个 SID 一条）与 `[sif:alloc-iop-heap]` 作为常规证据。

### M0 收尾工作清单（5 项全部完成，2026-11-18）

- [x] **1. EE 侧 RPC 直连宿主**（2026-11-17 完成）
      `IopSubsystem::handleRpc` 改为已知 SID 的宿主服务优先直连，不再先走 IOP 模拟器；
      实测 `[sif:route] 0x80001300 -> dbcman`、`0x90000200 -> criadxi`，应答值与之前逐条一致，
      游戏正常进标题/episode。
      注：`sceSifAllocIopHeap` **暂不改**。试过改 EE 客堆分配，返回值从 IOP 地址 `0x120000`
      变成 EE 地址 `0x10c49c0`，游戏后续 SIF 传输仍按 IOP 地址解释该缓冲，直接黑屏。
      这一项要等 SIF 通路整体拆掉、DMA 不再按 IOP 地址取数时再做。
- [x] **2. 摘掉 ps2xIOP**（2026-11-18 完成）
      从构建中移除 IOP 解释器、IRX 加载器、SIF/DMA 模拟、SPU2 模型（`iop_spu2.*`）。
      验收：`work/ps2x-build` 产物里不再包含 ps2xIOP，游戏仍能启动。
      **做法**：新建 `work/ps2x/ps2xHost`（`ps2_host`），只保留 RPC 契约头、模块名簿、
      宿主服务（criadxi/dbcman/libsd/mcserv）和 `IopHeap`（2MB IOP 地址空间镜像 + 堆分配，
      不执行指令）。运行时改用 `HostServices` + `IopHeap`，删掉 IOP 周期推进和 SPU2 混音输出；
      `ps2xIOP` 目录整体删除。恢复方式：`git checkout <M0 第 1 步提交> -- work/ps2x/ps2xIOP`。
      **实测**：`build.ninja` 中 ps2xIOP 引用为 0；产物无 `spu2`/`iop_emulator` 符号；
      `[sif:route] 0x80001300 -> dbcman`、`0x90000200 -> criadxi`，criadxi 应答与之前一致；
      `[sif:alloc-iop-heap]` 恢复 64 对齐地址；游戏正常进标题 → episode 界面。
      **最终选择的地址方案**：不把 IOP 堆搬到 EE 内存，而是保留一块独立的 2MB IOP 地址镜像
      （`IopHeap`）。这样 `sceSifAllocIopHeap` 与 `sceSifSetDma` 的现有语义完全不变，
      SIF 通路留到后续单独拆。此前"划进 EE 内存"的设想已验证会导致黑屏，不再采用。
- [x] **3. 清理调试探针**（2026-11-18 完成）
      删除 `[Audio*]`、`[audiodump]`、`[sif:hist]`、`[sif:desc]`、`[sif:big]`、`[sif:dma]`、
      `[sif:callrpc]`、`[rpc:payload]`、`[sif:iopresult]`、`[rpc-sample]`、`[sif:bind]`、
      `[iop->ee]`、`[criadxi]`、`[mcserv]` 以及它们附属的统计表/签名表/AUDIODUMP 落盘逻辑；
      同时删掉只服务于这些打印的 `PS2X_ENABLE_IOP_RPC_TRACE` 选项。行为不变（提交 7a97df7、673c8b2）。
      保留 `[sif:route]`（每个 SID 首次出现一条）与 `[sif:alloc-iop-heap]`（每次分配一条）作为常规证据。
- [x] **4. 去掉 `PS2X_SKIP_IRX` / `PS2X_SKIP_AUDIO` 开关**（2026-11-18 完成）
      `run_user.sh` 删除 `PS2X_SKIP_IRX`、`PS2X_AUDIODUMP`；`Audio.cpp` 删除旁路判断，
      libsd 命令固定转发到宿主 libsd 服务（提交 71253f5）。
- [x] **5. 重新验收 M0**（2026-11-18 完成）
      **实测**（日志 `/tmp/run_user.log`，13:06:22 → 13:08:15，`exit 0`）：
      `[sif:route]` 三条全部命中（`0x80001300 -> dbcman`、`0x80000701 -> libsd`、`0x90000200 -> criadxi`）；
      IOP 堆 4 次分配全部 64 对齐（`0x120000` / `0x1208d0` / `0x161910` / `0x1621e0`）；
      `[Audio]` / `[rpc-sample]` / `[sif:hist]` 等探针为 0 行；无 panic，正常关闭窗口。
      游戏进标题 → episode 界面并可切换焦点，与第 2 步前无可感知差异。

**红线**：这 5 步里任何一步都不允许回到路线 A（修 IOP 解释器、让真实 IRX 跑对、补 SPU2/DMA/中断语义、对齐硬件时序）。
若遇到必须碰 IOP 才能解决的问题，停下来记录并询问，不要自行展开。

## 11. M0 第 1 步设计：EE 侧 RPC 直连宿主（已实现，2026-11-17）

**现状链路**
`sceSifCallRpc`（EE 桩）→ `PS2Runtime::handleIopRpc` → `IopSubsystem::handleRpc`
→ 先尝试 IOP 内的 guest server（现已不存在）→ 回落到 `IopService`（criadxi / dbcman / mcserv）。
问题：`IopService` 收到的 `GuestBuffer` 是 **IOP 地址**，EE 的发送数据要先经 SIF 拷进 IOP 的 server buffer，
接收也要从 IOP 内存再拷回 EE；`sceSifAllocIopHeap` 还依赖 IOP 堆。

**目标形态**
EE 桩直接调用宿主服务，`GuestBuffer` 语义改为 **EE 地址**（`IopHost::readGuest/writeGuest` 本来就映射 EE 内存）。

**落点（按改动量从小到大）**
1. 给 `IopService` 增加直连入口（例如 `handleHostRpc(sid, fn, GuestBuffer eeSend, GuestBuffer eeRecv)`），
   默认实现转发到现有 `handleRpc`，只有需要真实缓冲的服务覆写。
2. `criadxi` 改用它（仅需写 4 字节应答）；`dbcman` 的版本查询同理；`mcserv` 在 M5 再做。
3. EE 桩：`SifBindRpc` 对已知 sid 直接返回“已绑定”，`SifCallRpc` 走直连入口；`sceSifAllocIopHeap` 改宿主内存分配。
4. 保留旧 IOP 路径作为临时 fallback（编译开关），直连验证通过后删除第 2 步的 ps2xIOP。

**验收**：日志不再出现 SIF 传输/RPC 转发路径；`[criadxi]` 应答与现在一致；游戏正常进 episode 界面。

**实现结果**：没有新增 `handleHostRpc`；`RpcRequest` 里的 `send/receive` 本来就是 EE 地址，
所以只把 `IopSubsystem::handleRpc`（现 `HostServices::handleRpc`）改成宿主服务优先、
找不到才回退模拟器。`sceSifAllocIopHeap` 单独改 EE 客堆会导致黑屏，最终维持独立的
2MB IOP 地址镜像（见 §10 第 2 步）。

## 12. M1 修订：ES2 渲染路径闭环（2026-11-18）

**口径变更**：Linux 平台层（窗口/文件/按键/出图）已经跑通，M1 的真实内容是渲染路径与 Vita bring-up。
原 §5 的“Vita 上出现第一帧”太脆：游戏逻辑与画面都还在收，把 M1 压在一次真机首帧上不划算，
且 Vita 只能跑 GLES2，GPU 后端到时必然要返工。改以 **GLES2 为基线，先在 Linux 上把 GPU 路径做实**。

**决策**

- shader **运行时选择**：同一份代码内置 GL33 / ES2 两套，启动时按 `rlGetVersion()` 选。
  注意 raylib 在编译期就选定 API，所以“运行时切换”指代码不写死 shader，不是一份二进制跨 API。
- CPU 软光栅**保留为参考实现**，等 GPU 后端稳定后再删（不早于 M2 结束）。
- 渲染接口按 **3 个实现**（CPU / GL33 / ES2）的规模设计，不做通用“万能渲染抽象”；
  Vulkan/Metal 等有真实平台需求再新增实现。
- Vita 首帧降级为**冒烟测试**：只证明启动链路通，不承担画面要求，也不作为 M1 成败标准。

**步骤**

0. **摸清 GPU 后端现状**（最便宜，先做）：`PS2X_GS_BACKEND=gpu` 跑桌面，和 CPU 软光栅同帧对比。
   现在它只 readback 影子帧，能否上屏、是否与软光栅一致都未知。GL33 本身不对就先修 GL33，
   不同时改两件事。产出：GL33 与软光栅的差异清单。
   **【已完成 2026-11-18】结论：这份 GPU 后端是路线 A 时期为调速临时写的原型，不是成品，仅作参考草稿。**
   - 证据：`PS2X_GS_BACKEND=gpu` + `PS2X_GS_GPU_PRESENT=1` + `PS2X_GS_GPU_DISPLAY=1` 时，日志显示
     `drawn=8792`，但落盘帧全黑或纯灰；同一时段 CPU 软光栅帧正常。
   - 上屏闪烁的直接原因：`GPU_DISPLAY` 只用“非零字节”判断有效帧，纯灰的 clear 帧被当成有效帧。
   - 三条候选根因（只读调查，未逐一验证）：
     1. Present 的读回时机（跨线程/等到下一轮 pump 才取，而绘制当场读）；
     2. Present 只按 `fbp` 选 target，绘制按 `(fbp, fbw, psm)` 选，存在孪生 target；
     3. 显示源的 `fbp` 语义与 FRAME 的 `fbp` 未必一致。
   - 决定：**不在原型上逐条修 bug**；M1 第 1、2 步重写 present 与 target 管理，原型只作行为参考。
1. **抽 `GsRenderer` 小接口**：`init / present / uploadTexture(含脏块) / drawPrimitives / capabilities`；
   CPU 与 GL 实现先套壳接入，逻辑不改；选择方式 `PS2X_GS_BACKEND=cpu|gl|auto`。
2. **ES2 兼容化**：双版本 shader；去掉手写 VAO 依赖；**Present 改直接上屏**（readback 降为可选调试 dump）；
   检查 `mediump` 精度（坐标/颜色用 `highp`），调色板查表用纹理而非大数组循环。
   **【进行中 2026-11-18】已完成：shader 双版本、dirty 区回灌、Present 精确匹配 + 直接上屏。**
   实测（`PS2X_GS_BACKEND=gl PS2X_GS_GPU_DISPLAY=1 PS2X_GS_GPU_PRESENT=1`）：

   **第一轮结论已推翻一部分**：那 60 张“疑似显示缓冲”的 1024x512 纹理，dump 出来就是
   汉化说明原图（含 ATLUS 标志）——它们是真正的全屏层贴图，不是显示缓冲。真正的问题是
   **三角形路径的 STQ 没除以 Q**：全屏层 `q=0.05`、`s∈[0,0.031]`，直接当 UV 用只采样了
   纹理左上角 3%，放大成一片黄底。CPU 光栅与 GL 精灵路径都做了 `s/|q|`，只有三角形漏了。
   修复后 tick 450/480 的 GPU 帧与 CPU 结构一致（同 tick 对拍，颜色差异约 2/255）。

   随后又清理了三类“GPU 帧不可信却上屏”的情况：
   - `ztest != ZALWAYS` 的图元此前整块丢弃（记忆卡检查画面 650 个图元全被扔），
     无深度附件时改为近似“总是通过”，只保留 ZNEVER；
   - target 记录“自上次 Present 是否被 GS 写过”：OP 视频这类只走 VRAM 传输的帧回落 CPU；
   - 队列溢出（标题等 3D 帧每帧约 1 万图元，上限 8192）标记本帧不完整并回落 CPU。

   **当前边界**：2D 画面（记忆卡检查、汉化说明）GL 与 CPU 一致；OP 视频与标题 3D 场景
   因“无 GS 图元”或“命令量超过队列上限”仍显示 CPU 帧。OP 结束后 CPU 能正常到标题
   （tick 960 的 CPU 帧是 PRESS ANY BUTTON），所以卡在黑屏是 GPU 上屏问题，不是游戏逻辑。
   下一步是 GPU 路径的吞吐（混合时逐图元复制目标区、每 tick 重新解码上传纹理）。
   状态所有权、同步触发点与实施顺序见 §13。
3. **桌面 ES2 构建**：独立构建目录，raylib 用源码 `GRAPHICS_API_OPENGL_ES2`。
   最大风险是 Linux 上 ES2 窗口创建（EGL/GLFW），卡住就停下来记录。
4. **三方对齐与验收**：CPU / GL33 / ES2 同帧截图，差异列清单逐项收敛；
   清掉 GPU 路径无意义的开销（每帧 4MB 快照、全缓冲清零）。
   验收：**标题与 episode 主画面 ES2 与软光栅一致**，差异为零或只剩已记录且不影响判断的项。
5. **Vita 冒烟（可延后）**：装 VitaSDK、出 eboot/vpk、静态一帧，不做性能承诺。

**验证策略（回答“参考画面本身有错怎么办”）**

- 已知渲染错误（如 32 块“罩子层”，见 `docs/archive-route-a/GS-渲染异常-排查记录.md`）的根因在
  **GS 前端/寄存器状态**（TEX0 的 TW/TBW 与硬件不一致，导致跨页采样），CPU 与 GPU **共用同一份解析结果**，
  所以这类错误必须在前端修，修 CPU 光栅不会解决，换 GPU 也不会。
- 因此验收分两层：
  1. **后端一致性**：同一帧 CPU vs GPU。用于抓“GPU 实现与既有语义不一致”，不证明画面绝对正确。
  2. **绝对正确性**：与 PCSX2 同位置截图对比。用于抓“两个后端一起错”的前端/语义错误。
- 开工前先做一次**错误分层**（限定范围，不展开大改）：把当前可见错误分成
  (a) GS 前端/状态、(b) CPU 光栅实现、(c) 未实现特性。只有 (a) 必须先修，(b) 可留作差异项，(c) 记录即可。
- 结论：**不以“CPU 画面正确”作为 GPU 开工前提**；但共用层（前端）的错误必须先修，否则两套后端会一起错。

## 13. GS 双后端：状态所有权与同步约束（2026-11-18，已定，待实施）

**背景**：GPU 后端不是"另写一个渲染器"，而是"给 VRAM 维护一份 GPU 能用的表示"。
前者只需要画对；后者还要保证两份状态一致。M1 第 2 步踩到的黑底、闪烁、标题卡死，
全部属于第二类，不是光栅化算法问题。

**当前事实（代码位置）**

- VRAM 只有一份：`PS2Memory::m_gsVRAM = new uint8_t[4MB]`（堆内存），两个后端通过
  `Initialize(vram, size)` 共用同一个指针（`ps2_memory.cpp` / `gs_frontend.cpp`）。
- CPU 后端直接读写这块内存；GPU 后端把它当**源数据**，上屏内容在 GL 纹理里。
- 现存副本：VRAM（系统内存）、CPU 纹理解码缓存（系统内存）、GL target + scratch（dGPU 在显存 /
  iGPU 在系统内存）、CPU 成品帧 640×448×4（系统内存，Present 用）。

**三条约束**

| 问题 | 答案 | 违反后的现象 |
|---|---|---|
| 谁说了算 | **VRAM 是权威**，GPU target 只是缓存 | 两份状态互相打架，黑底/缺图（当前 bug） |
| 什么时候搬 | **只在有人真要读的时候**（lazy），Present 从 GPU target 直接上屏 | 每帧一次全屏格式转换，Vita 上约 10ms/次 |
| 一次搬多少 | **只搬真正用到的那块**，流量与像素数成正比 | 每图元拷整屏 → 标题帧约 6.9GB/帧 |

第三条的量级：`3000 图元 × 1.15MB × 2（读+写）≈ 6.9GB/帧`，而 PS2 原机总流量约 1～2GB/s。
这是标题画面崩塌的直接原因，也是"逐图元拷贝目标区"必须删掉的理由。

**可观察顺序点（lazy 的触发点清单）**

优化可以推迟搬运，但不能改变游戏能观察到的顺序。触发点固定为：

| 事件 | 必须做的事 |
|---|---|
| local→host 读取 | 先 flush 对应 target → VRAM |
| local→local 拷贝 | 先 flush 源区域 |
| 图元采样某纹理页 | 该页 generation 变了就先上传；与当前 target 内存重叠时按 feedback 拷贝 |
| 调试 dump / 截图 | 先 flush |
| Present | **不 flush**，直接用 GPU target 上屏 |

顺序红线：同一 target 内的图元**不得重排**（PS2 没有深度缓冲，遮挡靠提交顺序）；
transfer / flush 是屏障；只有内存完全不重叠的不同 target 之间才允许排序。

**feedback 的精确条件**

不是"每个半透明图元都拷目标"。只有图元要采样的纹理与当前 target 的内存范围重叠时才需要拷贝；
其余情况用固定功能 blend。P3FES 里真正的 feedback 图元很少，这才是删掉逐图元拷贝的前提。

**布局改造的结论**

- 改**存储**布局（内部一律线性）不安全：同一块区域会被不同 TBW/PSM 重解释；local→host 读到的是
  原始字节，必须是 PS2 布局；帧缓冲被当纹理采样同理。这些是 PS2 的合法语义，不能改。
- 能改的是**边界**：VRAM 保持 PS2 布局；纹理缓存按 `(tbp, tbw, tw, th, psm, clut)` 分键；
  桌面上可把原始 VRAM 传成 GPU 纹理、在 shader 里做地址/调色板计算，省掉 CPU 解码。
  ES2 没有 texelFetch/整数纹理，Vita 仍保留"CPU 解码 + 上传"。

**平台代价模型（决定实现形状）**

| | 桌面独显 | 桌面核显 | Vita（UMA + 瓦片 GPU） |
|---|---|---|---|
| VRAM→纹理 | 过 PCIe | 同内存 memcpy | 同内存，需 cache 写回 |
| 切换 FBO | 便宜 | 便宜 | **贵**（瓦片 resolve） |
| GPU→CPU 读回 | 贵 | 便宜 | 便宜，但要同步 |

所以：**少切换、少拷贝、固定功能混合优先**，三个平台都受益。Vita 另外两条硬约束：
VRAM 必须 128 字节对齐且是 GXM 可访问内存块；CPU 写完要 `sceKernelDcacheWritebackRange`。

**实施顺序**

1. 删除逐图元的整屏拷贝：能映射到 GL/GXM 固定功能 blend 的走 blendFunc，只有 feedback 才拷；
2. 补齐"读 flush / 写失效"与 dirty 区（当前黑底即漏了一条背景路径）；
3. 纹理按页失效，只重传变化的页；
4. 收敛命令量（队列上限 8192 之外还要减少每帧图元/draw call），再做 Present 零读回。

