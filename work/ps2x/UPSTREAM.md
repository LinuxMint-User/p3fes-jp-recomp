# 上游工具：PS2Recomp

- 仓库：https://github.com/ran-j/PS2Recomp （GPLv3）
- 本地位置：`work/ps2x/`（唯一一份，不要在别处再放副本）
- 引入方式：源码快照（非 submodule），基线提交 `f891b34`，快照日期 2026-11-15
- 重编译器：`work/ps2x-build/ps2xRecomp/ps2_recomp`（由本目录源码构建）
- 构建源目录可用 `grep CMAKE_HOME_DIRECTORY work/ps2x-build/CMakeCache.txt` 核对

## 规则

1. 升级只通过 `bash tools/sync_upstream.sh` 查看差异，人工决定，禁止自动合并。
2. 本地对上游的修改必须记在下表；重新生成后若上游已修同一问题，删除本地补丁。
3. 重编译器/分析器的修复属于“层 1 转译”，不要写进 runtime。

## 本地补丁记录

| 文件 | 原因 | 状态 |
|---|---|---|
| `ps2xRecomp/src/lib/function_emitter.cpp` | 延迟槽指令漏译修复 | 未验证（尚未与上游 diff 对照） |
| `ps2xRecomp/src/lib/ps2_recompiler.cpp` | 入口/数据区处理修复 | 未验证（尚未与上游 diff 对照） |
| `ps2xRuntime/src/lib/Kernel/Stubs/MPEG.cpp` | HLE 行为改动（ring patch / audio-from-ring 等）；`PS2X_MOVIE_TIME_MODE_FORCE` 临时补丁已删；C-097/C-113 及全部调试探针已于 2026-12-10 删除（PCM_DRAIN/DISP_FORCE 实验随探针移除） | 行为改动未逐条对照上游 |
| `ps2xRuntime/include/runtime/ps2_audio.h`、`src/lib/ps2_audio.cpp` | C-097：影片 ADX 实际播放 PCM 字节计数（已随探针清理删除） | 已删除（2026-12-10） |
| `ps2xRuntime/src/lib/Kernel/Stubs/MPEG.cpp` | C-105~C-109 只读探针：`[slotfeed]`、`[startstep]`、`[startgate]`、`[startstage]`；C-113 代消费（`movieRequestObjProbeHook` + `[startconsume]`） | 已删除（2026-12-10，C-115 判死后；OP 回归通过） |
| `ps2xRuntime/src/lib/ps2_runtime.cpp` | C-105~C-112 只读探针：`[mvch]`/`[mvch0]`(0x59C750/0x59C7EC)、`[startmiss]`(0x5806F0/0x580720) | 已删除（2026-12-10，第三批） |
| `ps2xRuntime/src/lib/Kernel/Stubs/MPEG.cpp` | 2026-12-10 第二批：CLOCK_EXP/QALIGN 从 `[clk]`/`[guard]` 探针钩子迁出为无条件补丁钩子（`movieClockCalcPatchHook`/`movieAudioClockPatchHook`/`movieGuardPatchHook`）；`PS2X_STREAM_PROBE` 默认关 | OP 回归通过（STREAM_PROBE=0） |
| `ps2xRuntime/src/lib/Kernel/Stubs/MPEG.cpp` | C-116 只读探针：`[stage]`(0x539460) 追加 `drv/drvVt/drvM24/g789028`（`PS2X_STREAM_PROBE` 门控） | 已删除（2026-12-10，第三批） |
| `ps2xRuntime/src/lib/Kernel/Stubs/MPEG.cpp` | C-117 只读探针：`[out]`(0x5395B0 计数/ra/f98)、`[stage]` 加 ra、`[mgate]`(0x5921A8 计数/返回值)；`[out]/[stage]/[stepent]` 限流改为固定间隔 | 已删除（2026-12-10，第三批） |
| `ps2xRuntime/src/lib/Kernel/Stubs/MPEG.cpp` | C-118 只读探针：`[m590408]`(0x590408 入块前 ra/a1/a2/a3/s3/v78/v170/ret，每 30 次) | 已删除（2026-12-10，第三批） |
| `ps2xRuntime/src/lib/Kernel/Stubs/MPEG.cpp` | C-118 只读探针：`[guard]`(0x596318/0x58A1F0/0x590B10，每 30 次，含 ra/out/ret) | 已删除（2026-12-10，第三批） |
| `ps2xRuntime/src/lib/Kernel/Stubs/MPEG.cpp`、`src/lib/ps2_runtime.cpp` | 2026-12-10 第三批：删除 MPEG.cpp 68 个探针钩子、streamProbe 安装链与 `movieTraceEnabled`；删除 ps2_runtime.cpp 常驻 `[startmiss]`/`[mvch]`/`[mvmcall]`/`[mvckpt]` 探针 | OP 回归通过（2026-12-10） |
| `ps2xRuntime/src/lib/ps2_memory.cpp` | C-151：`0x1000B400`（IPU 通道）补 DMA 完成语义——链模式按 tag qwc 累加，完成时推进 MADR、清 STR、置 D_STAT bit4；`PS2X_IPUDMA=1` 门控（默认关）+ `[ipudma]` 日志。不改 guest 记账字段 | 已验证（bsC 前进并回绕、bs10 回落、OP 播放） |
| `ps2xRecomp/src/lib/ps2_recompiler.cpp`、`include/ps2recomp/types.h`、`src/lib/config_manager.cpp` | 方案 A（C-157）：`[general] auto_entry_scan`（默认开）。在 `discoverAdditionalEntryPoints()` 内扫描非代码区 4 字节字，识别“连续 ≥3 个指向已解码指令”的指针表并注入 `guestFallbackEntryAddresses`；复用现有内部入口切片/独立入口合成路径。日志 `[auto-entry] scanned=… accepted=…`。未新增 `ElfParser` 访问器：`Section.data` 已暴露原始字节 | 已验证（2026-12-10） |
| `ps2xRuntime/src/lib/game_overrides.cpp` | C-158 只读探针：`PS2X_EVT_PROBE=1` 时用 `PS2_REGISTER_GAME_OVERRIDE` 安装 `0x36DA20/0x3B5530/0x3B5B20/0x3B5870/0x108590/0x3669C0/0x3B55D0/0x10A6A0` 只读钩子（`[evt]`/`[evtload]`/`[evt1shot]`/`[evtint]`/`[rate]`），不改 guest 状态；标 `TODO(remove)` | 已跑机（C-159，只读；待归因结束后删除） |
| `ps2xRuntime/src/lib/game_overrides.cpp` | C-160~C-168 只读探针扩展：`0x10A5B0`(`[evtread]`)、`0x10A560`(`[evtwait]`)、`0x194CC0`(`[evtnew]`)、`0x397400`(`[evtmesno]`)、`0x397410`(`[evtquery]`)、`0x397FD0`(`[evtobj]`)、`0x3941E0`(`[evtbuild]`)、`0x3A2FB0`/`0x39F300` 计数、`0x393D20`(`[evtreset]`)、`0x36E1F0`(`[evtrebuild]`)；`[evtsec]` 对前 4 个不同事件对象枚举段表；全部只读，`PS2X_EVT_PROBE=1` 门控 | 已跑机（C-167/C-168，只读；归因结束后随整组探针删除） |
| `ps2xRuntime/src/lib/game_overrides.cpp` | C-169 只读探针：`0x1B9620`(`[evtnode]`，打印 `h/node/st/f4/f14/f3c/f38`)、`0x1B92E0`(`[evtinit]`)、`0x36F2A0`(`[evtmount]`)、`0x36ED20`(`[evtview]`)；`[evtnew]` 增 `ra=` 且对 `proc=0x36ED20/0x1B9620/0x1B92E0` 无条件打印 | 已跑机（C-169，只读；归因结束后删除） |
| `ps2xRuntime/src/lib/ps2_vif1_interpreter.cpp`、`src/lib/ps2_runtime.cpp`、`src/lib/Kernel/Stubs/Pad.cpp` | C-198 只读探针：`PS2X_VU0_PROBE=1` 时打 `[vif0]`（VIF0 包/MPG/MSCAL/MSCNT 计数，`[vif0:mpg]`/`[vif0:start]` 前 8 条）、`[vu0mp]`（`executeVU0Microprogram` 前 8 次+每 300 次）；VIF0 的 MSCAL/MSCNT 分支只记录仍按原行为 `break`，不改变 guest 行为。`PS2X_PAD_PROBE=1` 时 `[pad:chg]` 只在按键/摇杆变化时打印（上限 200 条） | 已删除（2026-12-14，C-275） |
| `ps2xRuntime/src/lib/ps2_pad.cpp` | C-202：首次 `readState` 时 `SetGamepadMappings()` 注册本机手柄 GUID `030000003d4100003121000000010000`（`413d:2131 "Generic X-Box pad"`，GLFW 3.4 自带映射表没有）；`PS2X_PAD_MAP=0` 可关。不改 guest 语义，只补 host 输入映射 | 已跑机验证（C-203） |
| `ps2xRuntime/src/lib/Kernel/Stubs/Compatibility.cpp` | C-212 只读探针：`PS2X_HIT_PROBE=1` 时 `malloc_r` 对 `size>=0x10000` 打印 `[hit] malloc_r heap/size/ret`（定位碰撞源缓冲区分配是否返回 0） | 已删除（2026-12-14，C-275） |
| `ps2xRuntime/src/lib/ps2_runtime.cpp` | C-204 只读探针：`dispatchGuestBranch` 入口按 `sourcePc` 打印 `[mv]`：`0x1E0F78`→`f21(camYaw)`+基矩阵前 8 个 float、`0x1E0F90`→`f23(stick)`+矩阵、`0x1E0FA8`→最终基+`yawSum`+unit 节点位置 `[+0x30..0x38]`（`PS2X_MOVE_PROBE=1` 门控，只读不写 guest 内存） | 已删除（2026-12-14，C-275） |
| `ps2xRuntime/src/lib/gs/gs_frontend.cpp` | C-216：① 修 `TEXA.TA1` 取位（bits[23:16]，原 `>>32` 错读成 bits[39:32]）；② `PS2X_GS_TEX0LOG` 打印范围 0x2B00–0x2E00 扩到 0x2B00–0x3B00（原注释说打 0x3780 但实际打不到），开关默认关、只读；TEX0LOG 探针已于 2026-12-14 删除（C-275） | 待跑机验证（C-216）；TEX0LOG 已删 |
| `ps2xRuntime/src/lib/gs/gs_frontend.cpp` | C-227 **已回退**（C-228）：曾按手册把 `BITBLTBUF` 改成 `>>14/>>20/>>46/>>52`，导致记忆卡/LOGO/OP/标题/episode 全画面错位；现保持原位移 `>>16/>>24/>>48/>>56` | 已回退（C-228），勿再按手册直改 |
| `ps2xRuntime/src/lib/gs/gs_cpu_backend.cpp` | C-226 只读探针：`PS2X_GS_DUMPCT32=1` 时把落到 `0x2BC000` 的 CT32 256×256 上传原文导出 PNG（最多 4 张），用于人眼确认该 VRAM 内容 | 已删除（2026-12-14，C-275） |
| `ps2xRuntime/src/lib/gs/gs_cpu_backend.cpp` | C-261/C-266 只读探针：`UploadImageBytes` 里 `PS2X_GS_UPLOG=1` 时打印 `[upl]`（present/size/sbp/sbw/spsm/dbp/dbw/dpsm/rrw/rrh/x/y/dir/totalPx）；C-266 起改为记录全部 `size>=262144` 上传（≤800 条），不再只盯 `dbp=0x2c60` | 已改，待用户重编跑机（TODO(remove)） |
| `ps2xRuntime/src/lib/gs/gs_cpu_backend.cpp` | C-364 只读探针 `PS2X_GS_RAWDATA=1`：对云图 0x2c60 与 5 个小层 10 个 DBP 把上传源数据写 `/tmp/ps2x_raw_<dbp>_<size>.bin`，打 `[rawdata]`；供离线 GS 布局合成；默认关，TODO(remove) | 已改，待用户增量重编跑机 |
| `ps2xRuntime/src/lib/gs/gs_cpu_backend.cpp` | C-383 A/B `PS2X_GS_PCSX2_TEXINV=1`：UploadImageBytes 不再全清，只按上传页范围重叠失效（整条目；PCSX2 风格，非最终修法）；默认全清 | 已改，待用户增量重编跑机 |
| `ps2xRuntime/src/lib/gs/ps2_gif_arbiter.cpp` | C-387 探针 `PS2X_GS_GIFORDER=1`：submit/drain 打 `[giford]` 顺序/path/p2hl/p3img/size/tag；默认关 | 已改，待用户增量重编跑机 |
| `ps2xRuntime/src/lib/Kernel/EeScheduler.cpp` | C-399 按 PS2 EE 协作式语义：`PS2X_EE_COOP_SCHED` 默认 1 关闭同优先级时间片，`=0` 回退；高优先级抢占保留 | 已改，待用户增量重编跑机 |
| `ps2xRuntime/src/lib/gs/gs_gpu_backend.cpp` | C-266 只读探针：`PS2X_GS_T8DUMP=<起始帧>` 时，对每个首次出现的整屏 T8 512×512 图元按真实路径 `SnapshotTexture` 解码导出 `/tmp/ps2x_t8dump_tbp<hex>_f<frame>.png`（≤16 张）并打印 `[t8dump]` | 已删除（2026-12-14，C-275） |
| `ps2xRuntime/src/lib/ps2_runtime.cpp` | C-209/C-210 只读探针：`dispatchGuestBranch` 入口按 `targetPc` 计数地面/碰撞链（`0x1CEB00/0x317630/0x311380/0x31E170/0x1EDBA0/0x1EED30/0x1E9020`）、HBN 装载（`0x1E6E50/0x1E7430/0x1E7610`）、槽位注册（`0x317350/0x316FC0/0x316590/0x316E70/0x319870`）与 `0x317630` 内调（`0x31D8C0/0x31DCA0/0x31F4C0/0x3184B0/0x313390/0x314C30`），每 100 万次分发打印 `[hit]` 汇总 + 前几次 `upd4 mgr=`/`reg`/`hbnload` 参数（`PS2X_HIT_PROBE=1` 门控，只读）；C-211 追加 `reg350 unit/d8/d4/d6/uDC` 与 `regFC0 unit/mgr/uDC/mgr11C` 前几次打印 | 已删除（2026-12-14，C-275） |

| `ps2xRuntime/src/lib/ps2_runtime.cpp`、`src/lib/gs/gs_frontend.cpp` | R188–R196 标题淡入 TEX0 只读探针：`PS2X_GS_TEX0PROBE=1` 门控（`tools/run.env` 已关，符合“探针默认安静”）：① `gs_frontend.cpp` `writeRegisterUnlocked` TEX0 分支命中 T8/tbw=8/tw=9/th=9 且 tbp∈[0x2B00,0x3B00] 时调 `ps2Tex0ProbeNote`；② `ps2_runtime.cpp` `Store32` 对 0x10008000..0x1000A100 记录 guest ctx、`dispatchGuestBranch` 对 0x4F0ED0/0x4D7780/0x4F1B20/0x4F1C10 打 `[callprobe]`、首命中 dump `[tex0kdump]/[tex0tbl]`；③ 启动固定 `g_ps2SlotWatchBase=0x9B1300`（2026-12-14 已删除固定/自动挂载，避免 4000 行刷屏）；`run.env` 默认关。只读不写 guest | 保留（默认关；R188–R196 已跑机） |
| `ps2xRuntime/src/lib/Kernel/EeScheduler.cpp`、`src/lib/Kernel/Stubs/{Compatibility,Pad}.cpp`、`src/lib/gs/{gs_cpu_backend,gs_frontend,gs_gpu_backend}.cpp`、`src/lib/{ps2_runtime,ps2_vif1_interpreter}.cpp` | 2026-12-14 探针清理（C-275）：删除已结束调查的探针/无门控日志：`PS2X_PAD_PROBE`+`[pad:out]`/`[padread]`、`PS2X_VU0_PROBE`、`PS2X_MOVE_PROBE`、`PS2X_HIT_PROBE`、`PS2X_GS_BTBLG`、`PRIMSUM/PRIMTBP`、`FSDUMP/TEXVAR/T8DUMP`、`DUMPCT32/L2L`、`TEX0LOG`、`[lay]` 60s 自动抓取、`[mvprobe]`/`[sjtrace]`/`[mvst]`、`[vsync-cb]`/`[pc-trace]` 及 checkpoint 轨迹；`TEX0PROBE` 去掉固定 `slotwatch 0x9B1300` 与自动挂载；保留 `UPLOG`/`UPWATCH`/`FSLAYER`/`TEX0PROBE`（默认关）与暂停中的 `EVT_PROBE`（默认关）；`tools/run.env` 关闭全部诊断探针。净删约 1.2k 行；补改 `TEX0PROBE` 的 `[callprobe]` 门控按值 `'1'` 判断 | 编译/跑机验证通过（2026-12-14，`[callprobe]`=0，无 error，画面同基线） |
| `ps2xRuntime/src/lib/Kernel/Syscalls/{Thread,Sync}.cpp`、`src/lib/Kernel/EeScheduler.cpp`、`src/lib/Kernel/Stubs/{MPEG,Pad}.cpp`、`src/lib/{ps2_pad}.cpp`、`src/lib/gs/gs_gpu_backend.cpp` | 2026-12-14 旧诊断日志加开关（C-276）：`PS2X_THREAD_PROBE`（`[ee:wakeup]/[ee:wake]/[ee:suspend]/[ee:resume]/[ee:prio]/[ee:get-tid]`）、`PS2X_SCHED_PROBE`（`[sched*]/[resume]/[ee:invoke*]`）、`PS2X_MOVIE_RING_PROBE`（`[ring*]`）、`PS2X_SEM_PROBE`（`[ee:sem-*]/[mpegsem]`）、`PS2X_PAD_PROBE`（`[pad:call]/[pad:raw]/[pad:key]`）、`PS2X_GS_SPIKE_PROBE`（`[gpu:spike]`+重帧 `[gpu:prim]` 明细）；默认全关，签名表见 `docs/PROBES.md` | 编译/跑机验证通过（2026-12-14，exit 0、无 error、17,202 行；26 个门控标签均为 0） |
| `ps2xRuntime/src/lib/ps2_memory.cpp` | C-300 只读探针 `PS2X_GS_UPSRC_PROBE=1`：`appendData` 同块扫描 BITBLTBUF 值 `00 00 04 00 60 2c 04 00`，命中打印 `[upsrc] bitblt guest/srcAddr`；默认关，TODO(remove) | 已改，待用户重编跑机 |
| `ps2xRuntime/src/lib/ps2_memory.cpp` | C-299 只读探针 `PS2X_GS_UPSRC_PROBE=1`：`appendData` 在链组装时扫描 cloud marker 并打印 guest/srcAddr；`submitGifPacket` 首命中 dump `/tmp/ps2x_upsrc_chain.bin`；默认关，TODO(remove) | 已改，待用户重编跑机 |
| `ps2xRuntime/src/lib/ps2_memory.cpp` | C-298 只读探针 `PS2X_GS_UPSRC_PROBE=1`：`submitGifPacket` 对 Path1/2/3 的 GIF 包扫描 cloud 上传首 8 字节标记，命中打印 `[upsrc] path/base/off`；默认关，TODO(remove) | 已改，待用户重编跑机 |
| `ps2xRuntime/src/lib/ps2_vif1_interpreter.cpp`、`src/lib/vu/ps2_vu1_core.cpp` | C-297 只读探针 `PS2X_GS_UPSRC_PROBE=1`：在 `processVIF1Data` 与 VU1 `finishXgkick` 搜索 cloud 上传首 8 字节标记 `66 5d 4c 4a 62 56 4a 49`，命中打印 `[upsrc]`；默认关，TODO(remove) | 已改，待用户重编跑机 |
| `ps2xRuntime/include/ps2_runtime.h` | C-306/C-311 只读探针 `PS2X_GS_VALWATCH=<目标64位值>`：`ps2TraceGuestWrite` 在写入值等于目标值或其高 32 位时打印 `[valwatch]`（op/addr/size/vlo/vhi/pc/ra，≤64 条）；空/0=关，旧值 “1” 映射 cloud `0x00042c6000040000`；默认关，TODO(remove)。改头文件，按约定触发全量重编 | 已改，待用户全量重编跑机 |
| `ps2xRuntime/src/lib/ps2_runtime.cpp` | C-303/C-308/C-315/C-334/C-350/C-353 只读探针 `PS2X_GS_CALLRING_AT=<targetPc>`：`dispatchGuestBranch` 在目标 pc 命中时打印 `[callringat]`（a0/a1；C-350 仅记录 6 个目标 a0，上限 C-334 32→C-350 64）；仅 `PS2X_GS_CALLRING_RING=1` 时 dump 4096 项调用环（C-353，默认关）；`PS2X_GS_CALLRING_DUMP=1` 时另 dump a0 起 0x200B（`[callrec]`）；需 `PS2X_GS_UPWATCH` 非空；默认空/关，TODO(remove) | 已改，待用户增量重编跑机 |
| `ps2xRuntime/src/lib/ps2_runtime.cpp` | C-294 只读探针 `PS2X_GS_BLTPACK_PROBE=1`：`dispatchGuestBranch` 在 GIF A+D 包构造入口 0x4F0130/0x4F0360 打印 `[bltpack]`（f/src/a0..a3/t0/t1/s6/fp/[fp+8]/dbp，≤5000 条），用于确认 cloud `dbp=0x2c60` 是否走此路径；默认关。C-295 已跑机：`[bltpack]`=0，该路径排除 | 已跑机（C-295），待清理（TODO(remove)） |
| `ps2xRuntime/src/lib/ps2_runtime.cpp` | C-278/C-281/C-282/C-283/C-287 只读探针 `PS2X_GS_UPDESC_PROBE=1`：`dispatchGuestBranch` 在 `targetPc==0x4DBF40` 时打印 `[updesc] n/f/src/a0..a3/ra/sp` 与 `a1` 结构前 `0x40` 字节（16 个 dword），在 `sourcePc==0x4DD9E0 || sourcePc==0x4CEDA4` 时打印 `[upalloc] target/a0..a3`，在 `sourcePc∈[0x4DBF40,0x4DE070)` 时打印 `[uptrace] target/kind/a0..a3/s4/fmt`，在 `sourcePc==0x4DCE48` 时打印 `[upfmt] s4/s3/dW/dH/dBpp/d18/d20/s32c/s330/s310`，在 `sourcePc==0x4DD3E4` 时打印 `[upfmt2] s4/s3/s32c/s330/s310`，并在 `sourcePc∈[0x4CEC80,0x4CEDF0)` 时打印 `[upcall] target/a0..a3/a1 描述符字段`，各带条数上限；另 include `runtime/gs/gs_cpu_backend.h` 取 `PresentCount()`。只读不写 guest；另 `PS2X_GS_UPWATCH` 非空时 `dispatchGuestBranch` 维护 4096 项 guest 调用环（C-296），供 `[upw]` 命中云图上传时打印 `[callring]`（C-290），`gs_cpu_backend.cpp` 在 `dst=0x2c6000,bytes=0x40000` 时调用。 | 已改，待用户重编跑机（TODO(re-eval)） |

核对前按“本地补丁仍然存在”处理；确认上游已修后再删除本地补丁。

## 已知上游线索

- 提交 `f4309cd`（2026-08-11）：EE scheduler 重构，含 `bad wip mpeg fix`、`cheap copy from host`。
- PR #412：GetPicture 无帧时调用 libmpeg NoData 回调。
- PR #414：无 CD 数据流时结束 `sceMpegIsEnd`。
- PR #376：`sceMpegCreate` 清 end-of-stream word。
