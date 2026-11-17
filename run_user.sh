#!/bin/bash
# 项目内固定副本：bash run_user.sh
# 在“你自己的终端”里运行：由你手动操作窗口，日志同时写到 /tmp/run_user.log 供 AI 分析
# 键位：←/→ 移动光标；C 或 ESC = ○；X/空格 = ×；回车 = Start
cd "/run/media/echan/DATA/项目/GitHub Projects/P3FES-port2psv-project/work/game" || exit 1
# 探针全部只读（受控实验已撤销）
export PS2X_WATCH="0x1708900,0x1708904,0x19ce86c"
# 记忆卡链路探针（[mcprobe]/[mcstate]）已在代码里常开：EE 侧 libmc/libdbc 关键函数入口
# + libdbc 共享状态区 0x998E40 的转储，用于确认 IOP 有没有把“通道就绪/卡信息”写回 EE。
# IPU 寄存器逐次访问日志（上限 400 条）：确认游戏是否真的依赖 IPU 硬件
export PS2X_IPUWATCH=1
# IOP 侧 SIO2 寄存器窗（0x1F808200-0x1F8082BF）+ DMA11/12 启动 + intrman 注册日志。
# 目的：确认记忆卡链路（libmc -> DBCMAN -> mc2man -> SIO2MAN）到底有没有走到 SIO2 硬件。
export PS2X_IOPHW=1
# 跟踪 DBCMAN(0x1da00) 与 MC2_S1/mc2man(0x21000) 这段区间里发起的导入调用，
# 看记忆卡链路的初始化到底停在哪一步。
export PS2X_IOPTRACE=0x1da00-0x2a100
# 绕过 GS 纹理页缓存（直接读 VRAM）。开缓存时背景出现脏块（缓存未随传输失效）。
# 注意：变量名必须是 PS2X_TEXCACHE（之前写成 PS2X_TEXTCACHE，导致这个开关一直没生效）。
export PS2X_TEXCACHE=0
# GS 纹理寄存器探针：打印大背景图元的 tbp/tbw/psm/clut 等
export PS2X_GS_PROBE=1
# 解码后贴图 dump（线性 RGBA，/tmp/ps2x_dec_*.raw）
export PS2X_TEX_DUMP=1
# 定点像素合成追踪：每 15 帧打印这几个像素上的每一层绘制（只读）
# 前 4 个是老的；后 5 个落在"死白块/青色横条/正常深蓝"里，用来定位是哪一层画出来的
export PS2X_GS_TRACE="450,320;300,150;120,120;500,60;200,120;170,125;560,40;450,300;100,250"
# 一次性 VRAM 全量快照（每 400 帧一张，只保留最近两张），跑完写出 /tmp/ps2x_vram_*.bin
export PS2X_GS_VRAM_DUMP=400
# 上传监视：凡写入这几个区块的 GS 图片传输全部打印（dbp/dpsm/dbw/rrw/rrh + 源数据前 8 字节 + 写前 VRAM）
# 前两个是帧缓冲（0x000000 / 0x118000）：验证"影片没停、还在往帧缓冲写东西"。
export PS2X_GS_UPWATCH=0x000000,0x118000,0x2BC000,0x2FE000,0x378000,0x380000,0x3C0000,0x2FC000
# 顺序探针：给 [upw] 上传和 0x3780 的采样都打上"帧号 + 帧内图元序号"，用来判断同一帧里
# "先采样后写完"是否发生（若是，说明是提交时机问题，不是寻址/数据问题）。
export PS2X_GS_TEXORDER=1
# TEX0 写入探针：只打印 0x3780~0x3800 段，确认游戏是否写过 tbp=0x37c0
export PS2X_GS_TEX0LOG=1
# 受控实验：按"图层"屏蔽（1 层 = 1 个矩形 = 连续 2 个三角形，同 PS 图层直觉）
# 这个界面：第 0 层=最底云、1~5 = 中间几层雾/格栅、第 6 层=前景云，第 7+ 层=按钮/文字/剪影
# 例：关掉第 3 层 -> PS2X_GS_SKIP_LAYER=3 ；关掉第 1~3 层 -> PS2X_GS_SKIP_LAYER=1-4
# export PS2X_GS_SKIP_LAYER=0
# 受控实验：按**贴图基址**整层屏蔽（比按图元序号更准，只关掉采样这张贴图的图元）
# 支持 "基址:格式" 只屏蔽该基址下指定 PSM 的图元：
#   0x3800 这块 VRAM 每帧被至少 3 种格式复用（T8 512x512 / T4 1024x512 / CT16 小图）
# 已测得：整块屏蔽 0x3800 → 白碎块变黑；只屏蔽 T4(0x14) → 黑碎块变白（白碎块由 T8 那层画出）
# 第 2 步：改回整块屏蔽 0x3800，看"改回去就好了"能否复现。
# export PS2X_GS_SKIP_TBP=0x3800
# 本轮判定实验：禁用 GIF 原生快速路径，强制所有上传走通用路径（看画面是否"稳定地坏/稳定地好"）。
export PS2X_GIF_NATIVE=0
# 记录被 direction 门控静默丢弃的上传包（判定通用路径是否吞数据）。
export PS2X_GS_TRXLOG=1
# 每帧打印两个帧缓冲的哈希 + 图元数，用于跨运行定位"第几帧开始分叉"。
export PS2X_GS_FBHASH=1
# 抓崩坏现场的完整绘制清单（顶点/TEX0/alpha/blend）+ 解码贴图。
# 手动操作到界面的时机不稳定，所以铺一串 tick：停在菜单上总能命中其中几个。
export PS2X_GS_DUMP_TICK=460,470,480,490,500,550,650,750,850
# 全量显存快照（4MB/张），挑几张够用，用于离线复算贴图。
export PS2X_GS_VRAM_DUMP_TICK=470,480,650,750
# 导出"真正上屏"的 RGBA 帧（/tmp/ps2x_frame_<tick>.rgba），用于离线看清画面到底坏在哪一层
export PS2X_FRAME_DUMP=470,480,650,750
# 判定实验：把指定贴图整张替换成"全透明"或"纯白"（用于二分定位坏图层）。
#   PS2X_GS_TEX_REPLACE=0x2fe0,0x3620   只替换这些 tbp（可写 0x2bc0:0x14 限定 psm）
#   PS2X_GS_TEX_REPLACE_MODE=white      默认 transparent
# export PS2X_GS_TEX_REPLACE=0x2fe0,0x3620,0x3a60,0x3400,0x3760
# export PS2X_GS_TEX_REPLACE_MODE=transparent
# 受控实验：只绘制 [lo,hi) 区间内的图元（按每帧提交序号，1 图元 = 1 三角形）
# 0-2  = 只画最底层那 1 个全屏四边形；0-14 = 画全部 7 组背景全屏层
# export PS2X_GS_ONLY_IDS=0-2
# 受控实验：跳过 ALPHA.B=0 的加法混合图元（定位"绿雾/发白"是否来自加法层）
# export PS2X_GS_SKIP_ADDITIVE=1
# 行级并行光栅化暂不启用（0 = 关闭）；PSV 上最多 3 线程，先把单线程路径做快。
export PS2X_GS_THREADS=0
# 音频取证：把每帧 0x880 字节的 EE<->IOP 音频数据包前 24 包落盘
# (/tmp/ps2x_audio_in_XX.bin / ps2x_audio_out_XX.bin)，判定它是 PCM 还是别的格式。
export PS2X_AUDIODUMP=1
# 受控实验（路线 B · M0）：不加载任何 IRX，音频/记忆卡等全部走宿主 HLE 服务。
# 用来验证"摆脱 IOP 后游戏是否仍能正常进标题与菜单"。
# 想恢复真实 IRX 链路时把下面这行注释掉即可。
export PS2X_SKIP_IRX=1
echo "[user] start $(date) watch=$PS2X_WATCH" | tee /tmp/run_user.log
../ps2x-build/ps2xRuntime/ps2EntryRunner SLPM_666.90 2>&1 | tee -a /tmp/run_user.log
RUN_EXIT=${PIPESTATUS[0]}
# 每轮结束后留存一份 VRAM 快照，用于跨运行比对（判定"数据层是否已经不一致"）。
[ -f /tmp/ps2x_vram_400.bin ] && cp /tmp/ps2x_vram_400.bin "/tmp/vram_run_$(date +%H%M%S).bin" && echo "[user] saved /tmp/vram_run_$(date +%H%M%S).bin"
# 日志也留一份，避免下一轮覆盖后无法跨运行对比。
cp /tmp/run_user.log "/tmp/log_run_$(date +%H%M%S).log"
# 定点显存快照也留存（同名覆盖，加时间戳避免下一轮冲掉）。
for T in 204 205; do [ -f "/tmp/ps2x_vram_t$T.bin" ] && cp "/tmp/ps2x_vram_t$T.bin" "/tmp/tdump_${T}_$(date +%H%M%S).bin"; done
echo "[user] exit ${RUN_EXIT} $(date)" | tee -a /tmp/run_user.log
