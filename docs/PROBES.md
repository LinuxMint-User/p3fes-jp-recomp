# 调试探针与日志开关签名表

> 最后更新：2026-12-16 21:00 CST。
> 用途：快速查询 `work/ps2x/ps2xRuntime` 里的调试探针开关（环境变量）及其控制的日志标签。
> 约定：`1` 开启，`0` 或空关闭（默认必须安静）；临时探针用完在代码里标 `TODO(remove)`。新增开关必须按值判断（`v[0] != '0'`），不要写 `getenv(...) != nullptr`（否则 `run.env` 里写 `=0` 也会开启）。部分旧探针仍按“是否设置”判断，关闭时请从 `run.env` 删除/注释整行，不要写 `=0`。行为补丁开关（`PS2X_MOVIE_QALIGN`、`PS2X_MOVIE_CLOCK_EXP`、`PS2X_IPUDMA`、`PS2X_STOP_ON_MISSING`、`PS2X_GS_BACKEND` 等）不属于探针，见 `tools/run.env` 注释与 `docs/DECISIONS.md`。

## 通用日志开关（2026-12-14 新增，默认关）

| 开关 | 控制的日志标签 | 说明 / 实现位置 |
|---|---|---|
| `PS2X_THREAD_PROBE` | `[ee:wakeup]` `[ee:wake]` `[ee:suspend]` `[ee:resume]` `[ee:prio]` `[ee:get-tid]` | 线程唤醒/挂起/恢复/改优先级/取线程号诊断；`Kernel/Syscalls/Thread.cpp`、`Kernel/EeScheduler.cpp` |
| `PS2X_SCHED_PROBE` | `[sched]` `[sched-t]` `[sched-g]` `[resume]` `[ee:invoke]` `[ee:invoke2]` | EE 调度器分发统计、线程调用排队、影片检查链恢复点；`Kernel/EeScheduler.cpp` |
| `PS2X_MOVIE_RING_PROBE` | `[ring]` `[ring-e]` `[ring-c]` `[ring-f]` | 影片环缓冲 claim/publish/rollback 聚合计数（每 512 事件）；`Kernel/Stubs/MPEG.cpp` |
| `PS2X_SEM_PROBE` | `[ee:sem-create]` `[ee:sem-signal]` `[ee:sem-wait-sys]` `[ee:sem-poll]` `[mpegsem]` | 信号量创建/等待/唤醒/轮询与影片解码信号量注入诊断；`Kernel/Syscalls/Sync.cpp`、`Kernel/Stubs/MPEG.cpp` |
| `PS2X_PAD_PROBE` | `[pad:call]` `[pad:raw]` `[pad:key]` | `scePadRead` 缓冲区地址、原始键值轮询与按键变化；`Kernel/Stubs/Pad.cpp`、`ps2_pad.cpp` |
| `PS2X_GS_SPIKE_PROBE` | `[gpu:spike]` `[gpu:prim]`（重帧明细） | 自动检测重帧（submits≥400，每 2s）并打印前 24 条图元细节（原自动触发已改为默认关）；`gs/gs_gpu_backend.cpp` |

说明：`PS2X_GS_GPU_VERBOSE` 控制正常路径的前 64 条 `[gpu:prim]` 详细打印，独立于 `PS2X_GS_SPIKE_PROBE`。

## 现有专项只读探针（默认关，按需打开）

| 开关 | 控制的输出 / 用途 | 实现位置 / 备注 |
|---|---|---|
| `PS2X_GS_TEX0PROBE` | `[tex0pc]` `[tex0pkt]` `[callprobe]` `[tex0kdump]` `[tex0tbl]` `[slotwatch]`；标题淡入 TEX0 写入链 | `gs/gs_frontend.cpp`、`ps2_runtime.cpp`；R188–R196 保留，默认关 |
| `PS2X_GS_FSLAYER` | `[fslayer]` 按帧汇总全屏纹理层 | `gs/gs_gpu_backend.cpp`；标题淡入层排查 |
| `PS2X_GS_UPLOG` | `[upl]` 上传上下文（仅 `size≥256KB`） | `gs/gs_cpu_backend.cpp` |
| `PS2X_GS_UPWATCH` | `[upw]` 指定 VRAM 区块的上传监视（值=地址，空=关）；非空时另维护 4096 项 guest 调用环（C-290/C-296） | `gs/gs_cpu_backend.cpp` / `gs_frontend.cpp` |
| `PS2X_GS_CALLRING_AT` | `[callringat]` 指定 guest 调用目标命中时输出 a0/a1（C-350 仅记录 6 个目标 a0：0x136DD48/0x136D4D8/0x136D8C8/0x136D838/0x136D568/0xC3BB28，上限 64；需 `PS2X_GS_UPWATCH` 非空）；仅当 `PS2X_GS_CALLRING_RING=1` 时另 dump 4096 项调用环；值=目标 pc，空=关 | `ps2_runtime.cpp` `dispatchGuestBranch`；C-303/C-350，默认关，TODO(remove) |
| `PS2X_GS_CALLRING_RING` | `1` 时在 `[callringat]` 命中时 dump 4096 项 guest 调用环；默认 `0`（C-351 发现 64×4096 环 dump 是标题页掉帧来源，C-353 加开关） | `ps2_runtime.cpp` `dispatchGuestBranch`；C-353，默认关，TODO(remove) |
| `PS2X_GS_CALLRING_DUMP` | `1` 时在 `[callringat]` 命中时另 dump a0 起 0x200 字节为 `[callrec]` 十六进制行 | `ps2_runtime.cpp` `dispatchGuestBranch`；C-315，需配合 `UPWATCH`/`CALLRING_AT`，默认关，TODO(remove) |
| `PS2X_GS_VALWATCH` | `[valwatch]` 按写入值抓 BITBLTBUF 头写入者：值=目标 64 位值（如 `0x00012c8000010000`；空/0=关；旧值 “1” 仍映射 cloud `0x00042c6000040000`），命中整值或其高 32 位时打印 op/addr/size/vlo/vhi/pc/ra（≤64 条） | `ps2_runtime.h` `ps2TraceGuestWrite`；C-306/C-311，默认关，TODO(remove) |
| `PS2X_GS_UPDESC_PROBE` | `[updesc]` 记录上传构造函数 `0x4DBF40` 入口 `f/a0..a3/ra/sp` 与 `a1` 结构前 `0x40` 字节；`[upalloc]` 记录 `src=0x4DD9E0` 或回退 `src=0x4CEDA4` 的间接调用 `target/a0..a3`；`[uptrace]` 记录 `src∈[0x4DBF40,0x4DE070)` 的调用边与 `s4+0x20` 格式字节（`[uptrace]` ≤5000 条）；`[upfmt]` 在 `src=0x4DCE48` 前打印 `s4/s3/dW/dH/dBpp/d18/d20/s32c/s330/s310`（≤3000 条）；`[upfmt2]` 在 `src=0x4DD3E4` 前打印 `s4/s3/s32c/s330/s310`（≤3000 条）；`[upcall]` 在 `src∈[0x4CEC80,0x4CEDF0)` 记录全部调用目标与 `a1` 描述符字段（≤3000 条）；`PS2X_GS_UPWATCH` 非空时在 `dispatchGuestBranch` 维护最近 4096 次 guest 调用环（C-296），`gs_cpu_backend` 在 `[upw]` 命中 `dst=0x2c6000,bytes=0x40000` 时打印 `[upwring]/[callring]`（≤4 次） | `ps2_runtime.cpp` `dispatchGuestBranch`、`gs_cpu_backend.cpp`；C-278/C-281/C-282/C-283/C-287/C-288/C-289/C-290 运行期描述符/基址回调/实际路径/DBP 字段/上传处理器/调用链证据，默认关 |
| `PS2X_GS_BLTPACK_PROBE` | `[bltpack]` GIF A+D 包构造入口 0x4F0130/0x4F0360：打印 f/src/a0..a3/t0/t1/s6/fp/[fp+8]/dbp（0x4F0130 DBP=a2&0x3FFF，0x4F0360 DBP=a3&0x3FFF，≤5000 条） | `ps2_runtime.cpp` `dispatchGuestBranch`；C-294/C-295 路径验证（C-295 已排除该路径），默认关，TODO(remove) |
| `PS2X_GS_UPSRC_PROBE` | `[upsrc]` 在 VIF1 数据、VU1 XGKICK 包与 `PS2Memory::submitGifPacket` 全 GIF 路径（Path1/2/3）搜索 cloud 上传首 8 字节 `66 5d 4c 4a 62 56 4a 49`；命中打印 `path=1/2/3`、`base/off` | `ps2_vif1_interpreter.cpp` `processVIF1Data`、`vu/ps2_vu1_core.cpp` `finishXgkick`、`ps2_memory.cpp` `submitGifPacket`/`appendData`；另 `appendData` 扫描 BITBLTBUF 值 `00 00 04 00 60 2c 04 00` 并打印 `[upsrc] bitblt`；C-297/C-298/C-299/C-300 一次性，默认关，TODO(remove) |
| `PS2X_EVT_PROBE` | `[evt]` `[evtload]` `[evtread]` 等事件/对话循环探针 | `game_overrides.cpp`；C-158~C-190 暂停分支，恢复首句语音排查时再开 |
| `PS2X_GS_XFERLOG` | `[xfer]` 每 60 场 GS 包/顶点/纹理上传吞吐 | `Kernel/EeScheduler.cpp` |
| `PS2X_GS_TRXLOG` / `PS2X_GS_TRXALL` / `PS2X_GS_TRXPSM` / `PS2X_GS_TRXCHK` | `[trx]` / `[trxa]` / `[trxpsm]` 图传记录与规格检查 | `gs/gs_cpu_backend.cpp`、`gs/gs_frontend.cpp` |
| `PS2X_GS_GPU_PRIMLOG` / `PS2X_GS_GPU_REGIONLOG` | `[gpu:prim]` / `[gpu:region]` 详细图元/区域日志 | `gs/gs_gpu_backend.cpp`；值可为过滤条件，空=关 |
| `PS2X_GS_PRIM3D` / `PS2X_GS_PRIM_BURST` | 3D 图元周期摘要 / 突发图元日志 | `gs/gs_gpu_backend.cpp` |
| `PS2X_GS_3DTEXDUMP`（及 `_FROM` `_TBP`） | `/tmp/ps2x_3dtex_*.png` 3D 纹理导出 | `gs/gs_gpu_backend.cpp`；导出图必须用户亲眼确认 |
| `PS2X_GS_RAWDATA` | `1` 时导出云图 `0x2c60` 与 5 个小层（10 个目标 DBP）的上传源数据到 `/tmp/ps2x_raw_<dbp>_<size>.bin`，并打 `[rawdata]`；C-364 离线 GS 布局合成用 | `gs/gs_cpu_backend.cpp`；C-364，默认关，TODO(remove) |
| `PS2X_GS_PCSX2_TEXINV` | `1` 时 `UploadImageBytes` 改为只失效与上传页范围重叠的已解码纹理（整条目；PCSX2 风格 A/B，非最终修法） | `gs/gs_cpu_backend.cpp`；C-383，默认关 |
| `PS2X_GS_GIFORDER` | `1` 时 `GifArbiter::submit/drain` 打 `[giford] sub/drn`，含顺序号、path、p2hl、p3img、size、tag；判读层2是否重排 | `gs/ps2_gif_arbiter.cpp`；C-387，默认关 |
| `PS2X_EE_COOP_SCHED` | 默认 `1`：按 PS2 EE 协作式语义关闭同优先级时间片轮转（正确路径）；`0` 仅紧急回退旧时间片（C-405） | `Kernel/EeScheduler.cpp`；C-399/C-400/C-405，默认开 |
| `PS2X_GS_DISPLAY_DUMP_EVERY`（及 `_FROM` `_LIMIT`） | 定期显示帧 PNG 导出 | `gs/gs_gpu_backend.cpp` |
| `PS2X_GS_FBHASH` / `PS2X_GS_PAGEHASH` | 帧缓冲/页面哈希日志 | `gs/gs_gpu_backend.cpp` |
| `PS2X_GS_VRAMDUMP_EVERY` / `PS2X_GS_VRAM_DUMP` / `PS2X_GS_FRAME_DUMP` | 4MB VRAM / 帧缓冲 dump | `gs/gs_cpu_backend.cpp` |
| `PS2X_GS_GPU_PIXTRACE` / `PS2X_GS_GPU_DUMP_*` | 像素追踪 / GPU 帧导出（`_FROM` `_INTERVAL` `_LIMIT` `_TO`） | `gs/gs_gpu_backend.cpp` |
| `PS2X_WATCH` | `[watch]` / `[slotwatch]` 内存地址写入监视（逗号分隔地址，空=关） | `ps2_runtime.h` `ps2TraceGuestWrite`；注意刷屏 |
| `PS2X_SIF_PROBE` | `[sif-chain]` `[sif-dma]` `[sif-desc]` SIF 通道传输日志 | `Kernel/Stubs/SIF.cpp` |
| `PS2X_MOVIE_*_PROBE`（如 `PS2X_MOVIE_PUB_PROBE`、`PS2X_MOVIE_OUTCB_WATCH`） | 影片发布/输出回调诊断 | `Kernel/Stubs/MPEG.cpp` |
| `PS2X_IPUCAP` / `PS2X_IPUWATCH` | IPU DMA 提交记录 / 地址监视 | `ps2_memory.cpp` |
| `PS2X_AUDIO_PROBE` / `PS2X_BGM_PROBE` / `PS2X_DUMP_BGM` | 音频/BGM 调试输出与 dump | 音频/SPU2 模块 |
| `PS2X_VU1_DUMPCODE` / `_DUMPDATA` / `_DUMPKICK` / `_STORETRACE` | VU1 微码/数据/启动/写入追踪 | VU1 解释器 |
| `PS2X_VIF1_DUMPUNPACK` | VIF1 unpack 数据 dump | `ps2_vif1_interpreter.cpp` |
| `PS2X_GS_TRACE` / `PS2X_GS_PROBE` / `PS2X_SAMPLE`（及 `_HZ`） | GS 跟踪 / 通用采样探针 | `gs/`、`ps2_runtime.cpp` |

## 用法

1. 在 `tools/run.env` 里把对应开关改为 `1`（或按注释填值），其余保持 `0`/空。
2. 运行：`bash tools/run.sh gl33 --env`，按标签切片日志，例如 `grep '^\[ee:wakeup\]' /tmp/run_user.log | head`。
3. 排查结束改回 `0`/空；若探针是临时的，删除代码并同步更新本表与 `work/ps2x/UPSTREAM.md`。
4. 新增/删除探针时必须同步更新本表；开关签名以代码中的 `std::getenv("PS2X_...")` 为准：

```bash
grep -rhoE 'getenv\("[A-Z0-9_]+"\)' work/ps2x/ps2xRuntime/src work/ps2x/ps2xRuntime/include | sort -u
```
