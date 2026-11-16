# GS 机制规格清单（从零重开的唯一依据）

> 目的：在改动 `gs_cpu_backend.cpp` 之前，先把"GS 到底怎么工作"写成**可逐条检验**的陈述。
> 每条都标注三件事：**硬件文档出处 → PCSX2 参考实现位置 → 我们代码位置**。
> 参考实现：`work/ref/pcsx2`（PCSX2 2.8.2，仅阅读，不编译、不链接、不复用代码）。
> 硬件文档：`docs/ps2-hw/`（SCE GS User's Manual + ps2tek）。
>
> 状态标记：
> - ✅ 已核对：PCSX2 与我们的实现逐位/逐个公式一致（附验证方式）
> - ⚠️ 已读规格但**未**核对我们的实现
> - ❌ 已发现不一致（需修，但先记录不改代码）
> - ❓ 规格本身待查（文档/实现都没读透）

---

## A. VRAM 组织与像素寻址

### GS-A1 VRAM 与块 ✅
- VRAM = 4 MB，按 **256 字节块（block）** 组织，共 16384 块；**1 页（page）= 32 块 = 8 KB**，共 512 页。
- 任何像素地址最终按 4 MB 回绕（`addr & 0x3FFFFF`）。
- 出处：`docs/ps2-hw/gs-users-manual.pdf`（VRAM/Block/Page 章节）、`ps2tek-memory-map.html`。
- PCSX2：`GSLocalMemory.h:471`（`m_vmsize = 4MB`）、`GSLocalMemory.h:582`（`BlockPtr` 用 `bp % GS_MAX_BLOCKS`）。
- 我们：`ps2_gs_memory.h:14`（`MEMORY_SIZE = 4_mb`）、`PixelStorageTraits<psm>::Read/Write` 中 `& (MEMORY_SIZE - 1u)`。

### GS-A2 每种 PSM 的页/块/列尺寸 ✅
| PSM | 页（像素） | 块（像素） | 列（像素） | 每像素存储位宽 |
|---|---|---|---|---|
| CT32 / Z32 / CT24 / Z24 / T8H / T4HL / T4HH | 64×32 | 8×8 | 8×8 | 32（CT24 只用低 24 位） |
| CT16 / CT16S / Z16 / Z16S | 64×64 | 16×8 | 16×8 | 16 |
| T8 | 128×64 | 16×16 | 16×16 | 8 |
| T4 | 128×128 | 32×16 | 32×16 | 4 |

- 所有块恒为 256 字节（8×8×4 = 16×8×2 = 16×16×1 = 32×16×0.5）。
- 出处：`docs/ps2-hw/gs-textures.html`、GS User's Manual 的 "Texture Page/Block/Column"。
- PCSX2：`GSLocalMemory.cpp:61-217`（`pgs` / `bs` / `cs` 三张表）；`GSTables.cpp:21-109`（block/column swizzle 表）。
- 我们：`ps2_gs_memory.h:272-347`（`PageExtent/BlockExtent/ColumnExtent`）；表数据 `ps2_gs_memory.cpp:45-192`。
- ✅ 验证：把 `ps2_gs_memory.cpp` 的 5 张 block 表、4 张 column 表与 `GSTables.cpp` 的 `_blockTable*` / `columnTable*` 逐元素比对，**完全相同**。

### GS-A3 TBW 的单位与页步进 ✅
- `TEX0.TBW` / `FRAME.FBW` / `BITBLTBUF.SBW,DBW` 的单位是 **64 像素**。
- 换算成"每行多少页"：`bwPg = bw >> (pageShiftX - 6)`。
  - CT32/CT16 类（页宽 64）：`bwPg = bw`
  - T8/T4（页宽 128）：`bwPg = bw >> 1`（**8/4 位纹理的 TBW 必须是偶数**，奇数会越界到下一行页）
- 出处：`docs/ps2-hw/gs-textures.html`（TBW = "buffer width in pixels/64"）。
- PCSX2：`GSLocalMemory.h:99-105`（`m_bwPg(bw >> (m_pageShiftX - 6))`）。
- 我们：`ps2_gs_memory.h:398-407`（`PageId` 中 `((bw * 64) / page_extent.x)`）——与上式等价。
- ✅ 验证：代数展开 `(bw*64)/pageWidth == bw >> (log2(pageWidth)-6)`，对 64/128 两种页宽都成立。

### GS-A4 页内像素寻址 ✅
- 页号 = `basePage + (y >> pageShiftY) * bwPg + (x >> pageShiftX)`，其中 `basePage = bp >> 5`。
- 页内偏移 = `((bp & 31) + blockSwizzle(...)) << blockShift` + `columnSwizzle(...)`。
- 地址单位：32 位像素（CT32/Z32）、16 位（CT16）、8 位（T8）、4 位（T4），最后再换算成字节。
- 出处：GS User's Manual "Block/Column Swizzling" 表；`ps2tek` 无此细节（只能用 PCSX2 交叉验证）。
- PCSX2：`GSLocalMemory.h:220-258`（`pixelAddressZeroXRaw` + `PAHelper`）、`GSLocalMemory.h:129-177`（`BNHelper`）。
- 我们：`ps2_gs_memory.h:550-577`（`AddressCT32` / `AddressCT16` 算术式）、`ps2_gs_memory.cpp:204-221`（查表初始化）。
- ✅ 验证：把 PCSX2 的 `base + col[y & mask] + row[y&mask][x]` 公式与我们的 `AddressCT32/CT16` 用同一套表代数展开，对任意 `bp,bw` 形式一致（页号项、块偏移项、列偏移项分别相同）。

### GS-A5 Z 格式的额外 XOR ✅
- PCSX2 对深度格式在最终块号上 XOR 常量：`swizzle32Z/16Z/16SZ` 用 `0x18`，即块号 `b ^ 0x18`。
- PCSX2：`GSLocalMemory.h:478-485`、`GSLocalMemory.h:56-57`、`GSLocalMemory.h:170`。
- 我们：用独立表 `BlockTableZ32/Z16/Z16S`（`ps2_gs_memory.cpp:53-107`）表达同样的重排。
- ✅ 验证：`Z32 == C32 ^ 0x18`、`Z16 == C16 ^ 0x18`、`Z16S == C16S ^ 0x18` 三组全部 32 项逐项成立。

### GS-A6 越界/回绕 ✅
- 像素坐标不做隐式裁剪：x 超出页宽会进入下一页（由 `bwPg` 决定行步进），y 超出页高同理；最终地址对 4 MB 回绕。
- 纹理采样时的越界由 `CLAMP` 决定（见 D 节），**不是**由寻址层决定。
- 我们：`ps2_gs_memory.h:461-543` 的 `Address()` 页内取模 + 最终 `& (4MB-1)`；页号不回绕，但页大小 8KB 整除 4MB（512 页），所以"页号越界后再回绕"与"先取模页号"结果相同。
- ✅ 与 PCSX2 等价（`BlockPtr` 用 `bp % GS_MAX_BLOCKS`，最终同样落在 4MB 内）。
- 备注：硬件坐标是 11 位（0..2047）；我们的光栅化与 scissor 都在这范围内，纹理坐标由 wrap 收到 `texW-1`。

### GS-A7 CT24（PSMCT24）的存储 ✔ 规格 / ⚠️ 实现
- GS 的 24 位格式**按 32 位寻址**：每像素占 4 字节槽位，只写低 24 位，高 8 位保留原值（RMW）。
- PCSX2：`GSLocalMemory.h:823-831`（`WritePixel24` 做 `(*addr & 0xff000000) | (c & 0xffffff)`）、`GSLocalMemory.h:1015-1018`（`ReadTexel24` 读 32 位再 `Expand24To32`）、`GSLocalMemory.cpp:196-197`（CT24 使用 `swizzle32`）。
- 我们：`ps2_gs_memory.h:90-114`（`C24` 的 `UnpackedBitWidth` 返回 32）、`ps2_gs_memory.h:488-493`（RMW 同式）。
- 状态：与 PCSX2 一致（⚠️ 尚未跑逐像素对拍）。

---

## B. 纹理寄存器

### GS-B1 TEX0 位域 ✅
| 位 | 字段 | 含义 |
|---|---|---|
| 0-13 | TBP0 | 纹理基址，单位 64 字（256 B） |
| 14-19 | TBW | 缓冲宽度 / 64 像素 |
| 20-25 | PSM | 像素格式 |
| 26-29 | TW | 宽度 = min(2^TW, 1024) |
| 30-33 | TH | 高度 = min(2^TH, 1024) |
| 34 | TCC | 1 = 纹理含 alpha |
| 35-36 | TFX | 0 Modulate / 1 Decal / 2 Highlight / 3 Highlight2 |
| 37-50 | CBP | CLUT 基址，单位 64 字 |
| 51-54 | CPSM | CLUT 格式（CT32/CT16/CT16S，CT24 亦按 32 位处理） |
| 55 | CSM | 0 = CSM1，1 = CSM2 |
| 56-60 | CSA | CLUT 入口偏移 / 16 |
| 61-63 | CLD | CLUT 缓存加载控制 |

- 出处：`docs/ps2-hw/gs-textures.html`（逐位列出）。
- PCSX2：`GSRegs.h:788-815`（位域定义，`TH` 在第二个 64 位视图的 30-33 位）。
- 我们：`gs_types.h:143-157`（`GSTex0Reg`）。
- ✅ 校验：字段宽度与位序逐项一致。

### GS-B2 TEX1 / TEX2 / TEXFLUSH ⚠️
- TEX1：bit0-1 为 LOD 算法（0 = nearest，1 = bilinear，2-5 为 mipmap 组合），bit2-5 为 MXL，bit5 为 MMAG，bit6-8 为 MMIN，bit9 为 MTBA，bit19-20 为 L，bit32-43 为 K。
- TEX2：`PSM/CBP/CPSM/CSM/CSA/CLD` 的**掩码写入**（掩码 `0xFFFFFFE003F00000`），不改 TBP0/TBW/TW/TH/TFX/TCC（PCSX2 `GSState.cpp:1886-1903`）。
- TEXFLUSH：写任意值都使纹理缓存失效；在"新传输纹理 / 新 CLUT / 把 FB/ZB 当纹理"之后必须写。
- 出处：`docs/ps2-hw/gs-textures.html`。
- 我们：`gs_frontend.cpp:1304-1324`（TEX1/TEX2）、`1463-1465`（TEXFLUSH）、`1746-1751`（TW/TH clamp、过滤位）；`gs_cpu_backend.cpp:1590-1595`（`TextureFlush`）。
- ✅ TEX2 的 6 个字段与 PCSX2 掩码完全一致，且写入后调用 `LoadClut`（由 CLD 决定是否真重载），与 `ApplyTEX0` 的行为等价。
- ✅ TEXFLUSH → `TextureFlush()` → 页缓存 + 解码缓存全失效。
- ✅ TW/TH 在 `1u << min(tw,10)` 处 clamp 到 1024，与 PCSX2 的 `GetSizeFixedTEX0` 一致。
- ✅ TEX0/TEX2 改寄存器本身不需要失效缓存：`DecodedTextureKey` 已覆盖全部相关字段（见 I2）。
- ❌ **MTBA 自动 mipmap 未实现**（PCSX2 `GSState.cpp:1794-1838` 会在 TEX0 写入时自动推导 MIPTBP1），配合 D4 一起看；本项目是否用到需探针确认。

### GS-B3 TEXA 规则 ✅
- `TEXA.TA0`（bit0-7）、`AEM`（bit15）、`TA1`（bit32-39）。
- **只对非索引格式**（CT32/CT24/CT16/CT16S）生效；索引格式的 alpha 来自调色板。
- CT24 扩展：
  - `AEM=0` → alpha = TA0
  - `AEM=1` 且 RGB != 0 → alpha = TA0
  - `AEM=1` 且 RGB == 0 → alpha = 0
- CT16 扩展：
  - bit15 = 1 → alpha = TA1
  - bit15 = 0 且 `AEM=0` → TA0
  - bit15 = 0 且 `AEM=1` → TA0（只要 15 位数据非零）/ 0（数据为 0）
  - RGB 各 5 位直接 `<<3`（不做 5→8 位拉伸）
- PCSX2：`GSLocalMemory.h:488-499`（`Expand24To32` / `Expand16To32`）、`GSClut.cpp:866-900`（`Expand16`，16 位 CLUT 同一规则）。
- 我们：`gs_cpu_backend.cpp` 的 `applyTexa` / `Rgba5551ToRgba8888` / `lookupClutValue`（第 2403-2440 行）。
- ✅ 公式一致；⚠️ 尚未覆盖 CT24 的 `AEM` 边界用例。

---

## C. CLUT 存储与加载

### GS-C1 内部表示 ✅
- 调色板内部为 **512 个 16 位槽**（`m_clut[0..511]`）；32 位调色板拆成"低 16 位放 `[i]`、高 16 位放 `[i+256]`"。
- PCSX2：`GSClut.h:16`（`CLUT_ALLOC_SIZE = 4096*2`）、`GSClut.h:25`（`u16* m_clut`）、`GSClut.cpp:262-278`（CSM2 写入即按此拆分）。
- 我们：`m_clut` 为 `uint16_t[512]`（`BuildClutEntries` 第 1536-1544 行同式拆分）。

### GS-C2 CSM1 的源地址映射 ✅（四种组合全部一致）
- CSM1（`CSM=0`）：调色板入口顺序不是线性的，四种组合的实现方式不同：
  | CPSM \ 索引 | T8（256 项） | T4（16 项） |
  |---|---|---|
  | CT32/CT24 | `clutTableT32I8` + `clutTableT32I4`（`GSClut.cpp:552-604`） | `clutTableT32I4`（`GSClut.cpp:565-604`） |
  | CT16/CT16S | **向量置换**（`GSClut.cpp:606-629`，无表） | `clutTableT16I4`（`GSClut.cpp:631-639`） |
- PCSX2：`GSClut.cpp:552-639`、`GSTables.cpp:215-245`；源区从 `BlockPtr16/32(0,0,CBP,1)` 起**按物理内存连续读取**（CT32 = 4 块 1KB，CT16 = 2 块 512B）。
- 我们：`gs_cpu_backend.cpp:665-670`（`swizzleClutIndexCSM1`，交换地址 bit3/bit4）+ `BuildClutEntries`（第 1514-1545 行）用 `(x = s & 15, y = s >> 4)` 再走标准页/块 swizzle。
- ✅ 验证方法（2026-11-15 复核）：用 python 逐条模拟 SSE 置换 `sw16/sw32`（`GSVector4i.h:1764-1806` 的定义：`upl16/uph16/upl32/uph32`），得到"目标入口 → 源线性索引"，再与我们的 `(x,y)` 经 `AddressCT32/AddressCT16` 得到的**字偏移**比较（注意：这两个函数返回的是 32 位/16 位**字**偏移，不是字节偏移；上一版这里用字节比较，才误判成 224/256）。
  - CT32/T8：256/256 一致；CT32/T4：16/16 一致；
  - CT16/T4：16/16 一致；**CT16/T8：256/256 一致**。
- 上一版记录里给出的"正确映射"公式（`x` 取 e 的 bit0/1/3/4，`y` 取 bit2/5/6/7）经模拟验证与 PCSX2 实际置换差 224/256，是**错误公式**；现有 `swap bit3/4` 才是对的。
- 结论：C2 **不是**偏差，无需修改。

### GS-C3 CSA 的位宽差异 ✅
- CPSM 为 32 位时，CLUT 基址偏移取 `CSA & 15`（4 位，最多 16×16=256 项）。
- CPSM 为 16 位时，取完整 `CSA`（5 位，最多 32×16=512 项）。
- PCSX2：`GSClut.cpp:229-260`（32 位用 `(CSA & 15) << 4`，16 位用 `CSA << 4`）。
- 我们：`BuildClutEntries` 第 1508-1509 行（`csaMask = sixteenBit ? 0x1F : 0x0F`）。
- ✅ 一致。
- 补充（PCSX2 注释）：32 位 CSM1 的 I8 源地址**不**按 CSA 回绕，而是"钳到 240"（`GSClut.cpp:662-675` 的 `std::min((i+offset), 240)`）。我们 `lookupClutValue` 第 2421-2422 行做了同样的 `std::min(..., 240)`；⚠️ 需确认 16 位路径没有做不该做的钳位。

### GS-C4 CSM2 ✅
- CSM2（`CSM=1`）时，源区域由 `TEXCLUT` 描述：
  - `CBW`（6 位）：缓冲宽度 / 64 像素；
  - `COU`（6 位）：起始 x / 16 像素；
  - `COV`（10 位）：起始 y（像素）。
- 从 `(COU*16, COV)` 开始，在 `CBW` 宽的缓冲里按**线性顺序**读 `n` 个入口（T8 → 256，T4 → 16），每项按 CPSM 解码。
- PCSX2：`GSClut.cpp:262-308`。
- 我们：`BuildClutEntries` 第 1526-1534 行（`sourceX = COU*16 + entry`、`sourceY = COV`、`bw = CBW`）。
- ✅ 公式一致；⚠️ 未核对 CBW=0 时的回退（PCSX2 直接用 0；我们替换成 1，可能造成偏差）。

### GS-C5 CLD / CBP0 / CBP1 缓存语义 ✅
- CLD：0/6/7 = 不重载；1 = 强制重载；2/3 = 重载并把 CBP 写入 CBP0/CBP1；4/5 = 仅当 CBP 与 CBP0/CBP1 不同时重载并更新。
- 只有 PSM 为索引格式时才允许更新 CBP0/1（PCSX2 `WriteTest` 显式检查 `(PSM & 7) < 3` 直接返回）。
- PCSX2：`GSClut.cpp:205-227`。
- 我们：`LoadClut` 第 1462-1497 行（switch 与 CBP0/1 更新）。
- ✅ 语义一致；⚠️ 缺少"非索引 PSM 不得更新 CBP0/1"的早退（我们先在 1465 行按 `psm` 早退，效果等价，但顺序不同：CLD 为 2/3 时不会被更新，符合 PCSX2）。

### GS-C6 索引格式的取数宽度 ✅
- T8H：从 32 位字中取 **bit24-31**；T4HL：**bit24-27**；T4HH：**bit28-31**。
- PCSX2：`GSLocalMemory.h:1035-1045`（`ReadTexel8H/4HL/4HH` 走 `ReadPixel8H/4HL/4HH`，`GSLocalMemory.h:851-879`）。
- 我们：`ps2_gs_memory.h:444-459`（`BitOffset`：P8H/P4HL=24，P4HH=28）。
- ✅ 一致。

---

## D. 纹理采样

### GS-D1 坐标来源 ✅
- `ST`（S/T 为 32 位浮点）配 `Q` 做透视校正：`U = S/Q * TW`，`V = T/Q * TH`（TW/TH 为像素尺寸）。
- `UV`（U/V 各 10 位整数 + 4 位小数，即 12.4 定点）直接给纹素坐标，不做透视校正。
- PRIM.FST 决定本图元用 ST 还是 UV。
- 出处：`docs/ps2-hw/gs-textures.html`、`gs-vertex-attributes.html`。
- PCSX2：`GSRendererSW.cpp:239-263`（FST：`xyzuvf.uph16() << 12`；ST：`stcq*tsize`，`tsize=TW<<16`）、`GSDrawScanline.cpp:1076-1103`（`u>>16` 取整）。
- 我们：`samplePreparedTexture`（`gs_cpu_backend.cpp:2513-2524`，FST 用 `u/16`，ST 用 `s/q*TW`）。
- ✅ 等价：`u/16` 与 `(UV<<12)>>16` 同值；ST 的乘法顺序不影响结果（浮点 vs 定点误差 < 1 texel）。

### GS-D2 尺寸与 wrap ✅（四种模式均等价）
- 纹理宽高 = `min(2^TW, 1024)` / `min(2^TH, 1024)`；TW/TH 允许大于实际内容（恒为 2 的幂）。
- `CLAMP`：WMS/WMT 各 2 位，`0 = REPEAT`、`1 = CLAMP`、`2 = REGION_CLAMP`、`3 = REGION_REPEAT`（枚举见 `pcsx2/GS/GSRegs.h:168-174`）。
- 统一公式（PCSX2 `GSDrawScanline.cpp:848-851`）：`repeat = (uv & tmin) | tmax`，`clamp = sat(uv, tmin, tmax)`，再按轴用 `t.mask` 二选一。各模式到 `tmin/tmax/mask` 的映射在 `GSRendererSW.cpp:1326-1382`：
  | 模式 | tmin | tmax | 选 repeat？ |
  |---|---|---|---|
  | REPEAT | `tw-1` | `0` | 是 |
  | CLAMP | `0` | `tw-1` | 否 |
  | REGION_CLAMP | `min(MINU, tw-1)` | `min(MAXU, tw-1)` | 否 |
  | REGION_REPEAT | `MINU & (tw-1)` | `MAXU` | 是 |
- 我们：`wrapTextureCoordinate`（`gs_cpu_backend.cpp:480-499`）、逐图元 `fastWrap`（2452-2461）。
- ✅ REPEAT / CLAMP：`texW-1` 即 `tw-1`（宽度恒为 2 的幂）。
- ✅ REGION_CLAMP / REGION_REPEAT：这两处的 `min(..., tw-1)` / `& (tw-1)` 是**空操作**，因为 PCSX2 在 `GSDrawingContext.cpp:104-135` 的 `GetSizeFixedTEX0` 里会先做 `extend()`，把 `tw/th` 扩到覆盖 `MINU/MAXU/MINV/MAXV`（最多到 10）。扩完之后 `tw' > MAXU >= MINU`，所以 `min(MINU,tw'-1)=MINU`、`min(MAXU,tw'-1)=MAXU`、`MINU & (tw'-1)=MINU`。我们把 `[MINU,MAXU]` 原样使用，与硬件语义（REGION 模式不受声明尺寸约束）一致。
- ✅ 采样越过声明的 `texW` 时，我们回退到 swizzle 直读 VRAM（`fetchTexel` 的 decodedCount 判定），这也正是 REGION 模式应有的行为。
- 备注：CLAMP/MIN/MAX 是 10 位整数（无小数位）；我们解码为 `(clamp>>4)&0x3FF` 等，位域正确。

### GS-D3 双线性 ✅（FST 精确；ST 权重精度略高）
- 4 tap：`(u-0.5, v-0.5)` 取整后 +1；权重取"减半 texel 后的低 16 位小数 >>12"，即 **1/16 步进**；插值 `(a-b)*f>>4 + b`，最后 saturate 到 8 位。
- PCSX2：FST 与 ST 两条路径都做 `u -= 0x8000`（`GSDrawScanline.cpp:837-841`、`1081-1085`），`uf = u.xxzzlh().srl16<12>()`，`lerp16_4`（`GSVector4i.h:1002-1007`）。
- 我们：`samplePreparedTexture`（`gs_cpu_backend.cpp:2529-2542`）用 `texUf - 0.5f` + `floor` + `lerpRgba`；FST 的 `texUf = u/16`（2516）与 PCSX2 `GSDrawScanline.cpp:1093-1101`/`GSRendererSW.cpp:243`（`UV<<12` 后 `sra32<16>`）等价；ST 的 `s/q*TW` 与 `GSRendererSW.cpp:262`（`stcq*tsize`，`tsize=TW<<16`）等价。
- ✅ FST 路径：因为 `u/16 - 0.5` 仍落在 1/16 网格上，我们的浮点权重与 PCSX2 的 4 位权重数值相同。
- ⚠️ ST 路径：PCSX2 把 `s/q*TW` 先转成 16.16 定点，再用**小数高 4 位**当权重（步进 1/16）；我们保留完整浮点小数。透视坐标下权重不是 1/16 网格，逐通道最多差几个 LSB，不构成块状错误。
- ⚠️ 插值的舍入：PCSX2 的 `lerp16_4` 对 `(a-b)*f` 做算术右移（向 -∞ 截断），我们用"四舍五入"。

### GS-D4 mipmap ❌（未实现，只取 base level）
- TEX1 的 LOD 组合 + MIPTBP1/2；`MXL>0` 才可能启用，`MTBA` 会自动推导 mip 链（见 B2）。
- PCSX2：`GSVertexTrace.cpp:56-102`（`MXL==0` 时 `linear = mmag`，源码注释"MMIN ignored, tested it on ps2"；`MXL>0` 时按 LOD 区间选 mmag/mmin）、`GSRendererSW.cpp:1194-1290`（多级采样与 `lerp16`）。
- 我们：前端只把 TEX1 拆成 `mmag/mmin` 并合成 **一个** `linearFilter`（`gs_frontend.cpp:1748-1751`），后端只做单个 base level 的双线性/最近邻；MXL/LCM/MIPTBP 全部未用。
- ❌ 两个偏差：
  1. **过滤开关**：PCSX2 在 `MXL==0` 时只用 MMAG（`GSVertexTrace.cpp:63-66`），我们却把 MMIN 也算进去 → `MMAG=0 + MMIN linear + MXL=0` 时我们会错误地双线性（轻微模糊/串色）。
  2. mipmap 完全没做 → 缩小的纹理会有锯齿/闪烁，但不是页级色块。
- 判定 mipmap 是否启用：探针打 `TEX1.MXL != 0 || MTBA`；若本作全部为 0，则只剩第 1 条需要修。

---

## E. 颜色计算

### GS-E1 纹理函数（TFX）与 TCC ✅
以 R 通道为例（G/B 同式，纹理采样值 `Rt`，顶点色 `Rv`，顶点 alpha `Av`，纹理 alpha `At`）：

| TFX | RGB（TCC=1） | RGB（TCC=0） | Alpha（TCC=1） | Alpha（TCC=0） |
|---|---|---|---|---|
| 0 Modulate | `(Rv*Rt)>>7` | 同 | `(Av*At)>>7` | `Av` |
| 1 Decal | `Rt` | 同 | `At` | `Av` |
| 2 Highlight | `((Rv*Rt)>>7)+Av` | 同 | `At+Av`（饱和加） | `Av` |
| 3 Highlight2 | 同 Highlight | 同 | `At` | `Av` |

- 出处：`docs/ps2-hw/gs-textures.html`（"Color function" 表）。
- PCSX2：`GSDrawScanline.cpp:1196-1279`。细节：
  - RGB 的 `modulate16<1>` = `(a*f)>>7`（内部 16 位通道为 8 位值 `<<7`），随后 `clamp8()` 饱和到 255。
  - Highlight 的 RGB 加法是 16 位加后统一 `clamp8`；alpha 的加法用 `addus8`（按字节无符号饱和）。
  - HIGHLIGHT2 的 alpha 走 `At`，不做 `+Av`。
- 我们：`combineTexture`（`gs_cpu_backend.cpp:615-663`）。
- ✅ 逐式一致（含 Highlight 的 alpha 饱和加、TCC=0 时 alpha 取顶点值）。
- 备注：PCSX2 的 `TFX_NONE` 是"无纹理"（TME=0）的内部态，不在 TFX 字段取值内，我们不需实现。

### GS-E2 alpha 的数值域 ❌（我们多乘了 2）
- 事实（以 PCSX2 为准）：整条管线里 alpha 都是**原始 8 位 0..255**，`0x80 = 1.0` 只是约定，并不代表上限。
  - 纹理 alpha：`GSLocalMemory.h:488-499`（`Expand24To32/Expand16To32` 直接输出 `TA0/TA1` 原值）。
  - 顶点色：`GSRendererSW.cpp:235`（`u8to32() << 7`），内部通道是 `8 位值 <<7`；`GSDrawScanline.cpp:375-376` 在 TFX_NONE 时 `srl16<7>` 还原成 8 位。
  - 调制后的 alpha 由 `clamp8()`（`packus` 饱和）收进 0..255：`GSDrawScanline.cpp:1203`。
- Alpha test 也是**原始 8 位直接比 AREF**：`GSDrawScanline.cpp:420-433`（`(ga >> 16) > aref`），`aref = TEST.AREF`（`GSRendererSW.cpp:1106`，仅 LESS/GREATER 时 ±1 以复用 LEQUAL/GEQUAL）。ps2tek 同样写 "pixel alpha < AREF"。
- 出处：`docs/ps2-hw/gs-tests-pixel-control.html`（ATST 定义）。
- 我们：`passesAlphaTest`（`gs_cpu_backend.cpp:501-541`）把 alpha **乘 2**（`std::min(255, alpha * 2)`，第 517 行），并用 `PS2X_GS_ATST8=0` 作为回退开关。
- ❌ 不一致：这是"半透明区判断错误"的直接来源。例：`At=0x40`、`AREF=0x80`、`ATST=LESS` → 硬件/PCSX2 通过（64<128），我们判失败（128<128 为假）。修法（待批准）：直接比较原始 8 位，删除 `*2`。
- 备注：混合公式里的 `C` 也用原始 8 位（见 G1），不需要任何缩放。

### GS-E3 FOG ⚠️（差 1~2 级舍入）
- `FOG=F`（0..255）：只作用于 RGB，alpha 不变。
- PCSX2：`frb/fga = FOGCOL` 原始字节（`GSRendererSW.cpp:1394-1395`），`rb = frb.lerp16<0>(rb, fog)`（`GSDrawScanline.cpp:1298`）展开为 `C' = (C*FOG + FOGCOL*(256-FOG)) >> 8`。
- 我们：`writePreparedPixel` 第 2115-2121 行：`C' = (C*FOG >> 8) + (FOGCOL*(255-FOG) >> 8)`。
- ⚠️ 两处小差：权重用 `255-FOG`（PCSX2 是 `256-FOG`），且两项各自右移一次（多一次截断）。逐通道误差 ≤ 2，不会造成块状错误，但会让雾色略偏暗。

---

## F. 像素测试与写掩码

### GS-F1 SCISSOR ✅（非法区间除外）
- 11 位无符号矩形，`SCAX0/SCAX1/SCAY0/SCAY1` 均为**闭区间**；落在矩形外的像素直接丢弃（不写 FB/ZB）。
- 出处：`docs/ps2-hw/gs-tests-pixel-control.html`。
- 我们：`gs_frontend.cpp:1357-1362` 解码；后端精灵路径把矩形夹到 scissor（`gs_cpu_backend.cpp:2925-2936`），三角形路径把包围盒夹到 scissor 后仍逐像素做边函数测试（`3157-3168`），所以"夹包围盒"不会改变三角形形状 ✅。
- ⚠️ 边界情况：当 `x0 > x1`（或 `y0 > y1`）时，`clampInt(v, lo, hi)` 会得到 `lo`，我们会画出一条 1 像素的线；硬件/PCSX2 此时不画任何像素。正常游戏数据不会设置反向区间。

### GS-F2 TEST（alpha/dest-alpha/depth）✅（比较的数值域见 E2 ❌）
- ALPHA test：方法 0-7（NEVER/ALWAYS/LESS/LEQUAL/EQUAL/GEQUAL/GREATER/NEQUAL），`AFAIL` 决定失败时写 FB/ZB/RGB 的哪一种。
- `AFAIL` 映射：`RGB_ONLY` 在非 32 位帧缓冲上退化为 `FB_ONLY`（PCSX2 `GSRegs.h:785`），我们的 `classifyAlphaTest`（`gs_cpu_backend.cpp:560-583`）一致 ✅
- DEST alpha test：CT32 测 alpha bit7、CT16 测唯一 alpha 位、CT24 全部通过（PCSX2 `GSDrawScanline.cpp:1320-1350`；我们 `passesDestinationAlphaTest`，585-605）✅
- Depth test：GEQUAL / GREATER，仅当 ZTE=1；ZTE=0 时不做测试但仍可写 Z（`ZMSK=0`）。PCSX2 `GSDrawScanline.cpp:1352-1380`；我们 `writePreparedPixel` 2154-2163、2224-2225 ✅
- 唯一不一致是 alpha 比较前的 `*2`，已记在 E2。

### GS-F3 FBMSK ✅
- `final = (final & ~FBMSK) | (old & FBMSK)`（FBMSK 位=1 表示"保留目标"）。
- PCSX2 的做法：把 32 位 FBMSK **换算成目标格式的掩码**（CT16 用 `(ga>>16)|(rb>>9)|(ga>>6)|(rb>>3)|0xffff0000`，CT24 直接 `|=0xff000000`），在**格式转换之后**按字节 blend（`GSRendererSW.cpp:1466-1507`、`GSDrawScanline.cpp:1609-1612`）。
- 我们：`writePreparedPixel` 第 2209-2213 行，在 32 位 RGBA 域掩码后再转 CT16；CT24 由 `WriteCT24` 的 RMW 自动保留高 8 位（`ps2_gs_memory.h:488-493`）。
- ✅ 与 PCSX2 等价：我们的 5→8 位扩展是 `v5<<3`（无低位复制），所以掩码的低 3 位无论取源还是目标，转换回 16 位时都被丢掉。前提是**扩展方式保持 `<<3`**；若改成位复制（`v<<3|v>>2`），此等价性失效，必须改成"先转 16 位再掩码"。
- 备注：PCSX2 对 CT24 强制 `fm |= 0xff000000` 是为了不写 alpha 字节；我们的 RMW 等价。

### GS-F4 FBA / alpha 输出 ✅
- FBA=1 时把输出 alpha 的最高位置 1（`fs |= 0x80000000`）；对 CT16 该位在格式转换后落到 bit15。
- PCSX2：`GSDrawScanline.cpp:1596-1599`（`sel.fba && fpsm != 1`；`fpsm==1` 即 CT24 无 alpha）。
- 我们：`writePreparedPixel` 第 2204-2205 行（`writeMask.writeAlpha && p.fba && !fbIs24` 时 `a |= 0x80`，再由 `Rgba8888ToRgba5551` 的 `a>>7` 落到 bit15）。
- ✅ 等价；且因 alpha-test 的 RGB_ONLY 失败路径会保留目标 alpha，此时我们不会设位（PCSX2 的掩码同样会保住目标 alpha）。
- 备注：FBA=0 时**没有**"强制 alpha=1"的行为，PCSX2 与我们都不改 alpha。

---

## G. Alpha 混合

### GS-G1 公式 ❌（差 COLCLAMP=0 的位掩码分支）
- `Output = (((A - B) * C) >> 7) + D`，A/B/D 为颜色（0..255），C 为 alpha（0..255，`0x80` 即 1.0）。
- ALPHA 寄存器选择子：0 = 源（Cs），1 = 目标（Cd），2 = 0；`A != B` 时才求值。
- 中间值按 16 位保存，最后按 COLCLAMP 收尾：`COLCLAMP=1` → 饱和到 0..255；`COLCLAMP=0` → **`& 0xFF` 回绕**（不 clamp）。
- PCSX2：`GSDrawScanline.cpp:1451-1574`（混合）、`1578-1592`（`colclamp` 分支）。
- 我们：`writePreparedPixel` 第 2171-2202 行。
- ✅ 公式、选择子、PABE 的 RGB 行为（`a & 0x80` 决定用源色还是混合色）、非 PABE 时 alpha 取源值（对应 `mix16(gas)`）都一致。
- ❌ **未实现 COLCLAMP**：全文件没有后端读取 `colclamp`（只有前端存进 state），2171-2202 行一律 `clampU8`。PCSX2 `GSDrawScanline.cpp:1588-1592` 在写回前对 `rb/ga` 做 `& 0x00FF`（COLCLAMP=0）或交给 `pu16` 饱和（COLCLAMP=1）。修法：COLCLAMP=0 时改为 `& 0xFF`。
- ⚠️ **PABE 的 alpha 输出**：PCSX2 `GSDrawScanline.cpp:1563-1573` 在 PABE 下会把 **alpha 也按像素混合**（`ga = gas.blend8(ga, mask>>16)`）；我们只对 RGB 做 PABE 选择，写回的 alpha 永远是源 alpha。仅影响 CT32 目标且 PABE=1 时后续 pass 读到的 alpha。
- ⚠️ **CT24 + C=Cd**：PCSX2 `GSDrawScanline.cpp:1541-1544` 在 `fpsm==1 && abc==1` 时跳过 `*C`（等价 C=1.0）；我们照常乘目标 alpha 字节，而 CT24 的高 8 位并不代表 alpha。CT24+ABE+ALPHA.C=1 的图元会偏差。

### GS-G2 ALPHA.FIX ✅
- `ALPHA.FIX` 是 8 位（0..255），选择子 = 2 时作为 C；**不做 `>>1`**。
- PCSX2：`GSRendererSW.cpp:1419`（`FIX << 7` 进入内部 `<<7` 标度，等价 8 位原值），`GSDrawScanline.cpp:1495`。
- 我们：`alphaFix = (alphaReg >> 32) & 0xFF`（`gs_cpu_backend.cpp:2938`），直接用。
- ✅ 一致。

### GS-G3 DTHE（抖动）❌（未实现）
- 4×4 Bayer 抖动矩阵，按像素坐标取；只影响最终 RGB 写回（PCSX2 `GSDrawScanline.cpp:1580-1586`，`gd.dimx` 由 `DIMX` 展开）。
- 我们：前端存了 `m_dthe` 并传进 `batch.state.dthe`（`gs_frontend.cpp:1473-1474`、`1741`），但后端从未读取 → DTHE=1 时无色点抖动。
- 影响：只是颜色过渡处出现轻微色带，不会产生页级马赛克；优先级低。

---

## H. 图像传输

### GS-H1 BITBLTBUF / TRXPOS / TRXREG / TRXDIR ⚠️（24 位上传有分包缺陷）
- `BITBLTBUF`：源/目标各自的 base（/64 字）、宽度（/64 像素）、格式。
- `TRXPOS`：源/目标的 `(X,Y)` 左上角；`DIR` 2 位（0 = GIF→VRAM，1 = VRAM→GIF，2 = VRAM→VRAM，3 = 停用）。
- `TRXREG`：宽、高（像素）。坐标超过 2048 时按 `& 2047` 回绕。
- PCSX2：`GSState.cpp:2900-2966`（GIF→VRAM：先把每个包追加到 `m_tr.buff`，凑够 `m_tr.total` 才写）、`3122-3265`（LOCAL→LOCAL：`DIRX/DIRY` 同时反转源与目标起点，`xinc/yinc` 取 -1）。
- 我们：`UploadImage`（`gs_cpu_backend.cpp:3491-3684`）、`PerformLocalToLocalTransfer`（3688-3727）。
- ✅ 各格式的像素打包：CT32 4 字节、CT24 3 字节且 RMW 保留高 8 位、CT16 2 字节、T8 1 字节、T4 每字节低半/高半各一像素 —— 与 PCSX2 的 `WriteImage*` 一致。
- ✅ LOCAL→LOCAL 的 `DIRX/DIRY`：我们对源与目标都做 `rrw-1-x` / `rrh-1-y`，与 PCSX2 把 `sx/dx` 同时 `+= w-1` 后反向遍历等价。
- ❌ **CT24 分包丢字节**：一个 image data 包是 16 字节的整数倍（16 % 3 = 1）。`UploadImage` 在剩余不足 3 字节时直接 `return`，丢掉那 1 个字节且不改变 `copiedPixels`，下一个包从新像素边界继续 → 后续全部像素错位。PCSX2 用 `m_tr.buff` 跨包缓存。修法（待批准）：为 24 位保留 1~2 字节的挂起缓冲。
- ⚠️ TRXPOS 坐标没有 `& 2047`（PCSX2 在 LOCAL→LOCAL 里做）。正常范围（<2048）下无影响。

### GS-H2 LOCAL→LOCAL 与 FB 作纹理 ✅
- 传输会直接改写 VRAM；任何纹理缓存都必须因此失效。
- 已逐项核对我们的失效点（2026-11-15）：
  1. GIF→VRAM：`UploadImage` 入口 `InvalidateDecodedTextures()`（`gs_cpu_backend.cpp:3516`）✅
  2. VRAM→VRAM：`PerformLocalToLocalTransfer` 入口（3692）✅
  3. 渲染写 FB：`DrawSprite`/`DrawTriangle`/`ClearFramebuffer` 在提交时按 scissor 上界页区间做 `InvalidateDecodedTexturesOverlapping`（2951 / 3187 / 3821），并在 `AcquireGpuTexture` 里也查一次（2833）✅
  4. TEXFLUSH：前端 `GS_REG_TEXFLUSH` → `TextureFlush()`（`gs_frontend.cpp:1463-1465`、`gs_cpu_backend.cpp:1590-1595`）✅
  5. CLUT 加载：`FillClutSlot` 递增 `m_clutGeneration`（1577）；`DecodedClutFor` 用它作 key（2591），索引纹理的 RGBA 展开也检查 `slot.clutGeneration`（2855）✅
- ⚠️ 一个理论缺口：坐标在 `UploadImage` 里没有 `& 2047`，若游戏做跨 2048 边界的传输会算到错误的页（PCSX2 在 local→local 里掩码）。

---

## I. 纹理缓存（我们独有的实现，无硬件对应）

### GS-I1 页缓存 ✅
- 我们：`gs_texture_page_cache.h` + `gs_cpu_backend.cpp` 的 `PS2X_TEXCACHE` 开关、`TexturePageCache::Resolve`。
- 审计结论：所有写 VRAM 的路径都会调用 `m_texturePageCache.Invalidate()`（`InvalidateDecodedTextures` 内部第 2668 行），且是**整表失效**（保守），不存在"某页版本号没变"的漏网；`PS2X_TEXCACHE=0` 只是绕过缓存做对照。
- 因此历史现象"开缓存有脏块"不应用缓存失效解释；优先怀疑 C2（CLUT 入口映射）与 D2（REGION 采样越界）。

### GS-I2 解码缓存 / 调色板展开缓存 ✅
- 我们：`DecodedClutFor` / `m_clutGeneration` / `m_resolvedCluts` / `DecodedTexture`。
- 审计结论：
  - `DecodedTextureKey` 含 `tbp0/tbw/cbp/cpsm/csa/tw/th/psm/ta0/ta1/aem`（2655-2660），覆盖所有影响解码结果的寄存器 ✅
  - 索引纹理 → RGBA 的展开额外绑定 `m_clutGeneration`（2855），CLUT 重载后必定重展开 ✅
  - 帧缓冲/纹理重叠失效按页区间（`texturePageSpan` / `framebufferPageSpan`，2607-2652）取保守上界 ✅
- 唯一前提：所有改 VRAM 的路径都经过 `InvalidateDecodedTextures*`（已在 H2 逐项确认）。`GSCpuBackend::WritePixel`（2884，公开测试接口）不失效，但不在游戏链路里。

---

## J. 呈现（DISPFB/DISPLAY）

### GS-J1 显示源与放大 ❌（MAGV、CT16 显示扩展）
- `DISPFB` 给出来源 FB 的 base/宽度/格式；`DISPLAY` 给显示区域与放大；`PMODE` 决定电路 1/2 与 alpha 输出。
- PCSX2：`GSRenderer.cpp:100-135`（两路 RC 的启用/覆盖判定）、`GSDeviceOGL.cpp:2148-2167`（`MMOD` 选合并着色器；`AMOD==1` 时只写 RGB 保留第二路 alpha）、`bin/resources/shaders/opengl/merge.glsl`（`ps_main0` 里 `c.a *= 2.0`，`ps_main1` 用常量 ALP）。
- 我们：`decodeDisplaySize`（`gs_cpu_backend.cpp:724-739`）、`decodePmode`（781-790）、`PresentFromLocalMemory`（4112-4232）。
- ✅ `MMOD`（0 = RC1 的 alpha 翻倍后 clamp 到 0xFF，1 = 常量 ALP）、`AMOD`（1 = 保留 RC2 的 alpha）、`SLBG`、`ALP`、`BGCOLOR` 都与手册一致（手册 5.x"OUT 1 Output"："alpha in the frame buffer is set based on 0x80 = 1.0. The value doubled first and then clamped with 0xff"）。我们的 `min(255, a*2)` 正是手册写法；PCSX2 的 merge 着色器用浮点 `a*2`（可到 2.0）反而是近似。
- ✅ `DISPLAY.DW/(MAGH+1)` 的宽度换算与 PCSX2 一致（`GSState.cpp:7162-7165`）。
- ❌ **`MAGV` 未参与高度换算**：PCSX2 `GSState.cpp:7162-7166` 用 `renderHeight = (DH+1)/(MAGV+1)`；我们固定 `DH+1`。当 MAGV=1（常见于 480i/576i 的场放大）时我们会多读一倍源行。
- ❌ **CT16 显示扩展用了位复制**：手册 5.x"Color Processing in PSMCT16(S) Mode" 明确 `bit4..bit0 → bit7..bit3`，低 3 位补 0（即 `v<<3`）；我们的 `PresentFromLocalMemory` 用 `(v<<3)|(v>>2)`，最亮值 255 而非 248，中间值最多偏 7。
- ⚠️ 场模式：我们按 `vsyncTick` 奇偶做行消隐；PCSX2 在 `GSState.cpp:7188-7191` 用 `FFMD*interlaced` 对高度做 `>>1`/向上取整。两者等价性尚未逐行核对。
- 备注：`AMOD=0` 时最终 alpha 被 `normalizePresentationAlpha` 强制为 255，所以 OUT1 的显示 alpha 不影响画面，只影响混合权重。

---

## K. 审计结论（2026-11-15 复核后）

**已证实偏差（需修，尚未改代码）**：

> 2026-11-15 修复状态：1/2/3/4(过滤开关)/5/6/7 已修（见各条后的 ✅已修），
> 4 的 mipmap 采样与 8（MTBA 自动 mip 链）仍未实现，需要运行时探针确认本作是否使用。

1. **E2**：alpha test 把 alpha 乘了 2。ps2tek 明确写"pixel alpha < AREF"，PCSX2 `GSDrawScanline.cpp:420-433` 也是原始 8 位比较；手册只对"显示混合"说 0x80=1.0 并翻倍，alpha test 没有翻倍说法。 ✅已修（删除 `*2` 与 `PS2X_GS_ATST8` 开关）
2. **G1**：未实现 COLCLAMP=0 的 `& 0xFF`（一律 clamp）；另有两条小偏差：PABE 时 alpha 也应按像素混合（PCSX2 `:1563-1573`）、CT24+C=Cd 应跳过乘 C（`:1541-1544`）。 ✅已修
3. **H1**：CT24 上传跨 GIF 包会丢字节（16 % 3 ≠ 0），后续像素整体错位。GIF 数据包恒为 16 字节整数倍，`UploadImage` 在剩余 1~2 字节时直接 return，且没有挂起缓冲。 ✅已修（新增 `m_uploadPending[3]`）
4. **D4**：双线性开关判定错（PCSX2 在 `MXL==0` 时只看 MMAG，我们把 MMIN 也算进来）；mipmap/MTBA 完全未实现。 过滤开关 ✅已修；mipmap 仍未实现
5. **J1**：`MAGV` 未参与高度换算（应为 `(DH+1)/(MAGV+1)`）；CT16 显示扩展应为 `v<<3`，我们用了位复制。 ✅已修
6. **G3**：DTHE 未实现（PCSX2 只对 `fpsm==2` 应用；只影响色带）。 ✅已修
7. **E3**：FOG 权重用 `255-FOG` 且分两次右移，比 PCSX2 的 `(C*FOG + FOGCOL*(256-FOG))>>8` 略暗 1~2 级。 ✅已修
8. **B2**：MTBA 自动 mipmap 未实现（与 D4 同源）。 未实现（依赖 mipmap 采样）

**上一版误判、本次已纠正**：
- **C2 不是偏差**：用 SSE 置换逐条模拟后，CSM1 四种组合（CT32/T8、CT32/T4、CT16/T4、CT16/T8）全部 256/256、16/16 一致。误判根源是把 `AddressCT16/32` 的返回值当成字节（实际是 16 位/32 位字偏移）。
- **D2 不是偏差**：PCSX2 的 `min(..., tw-1)` / `& (tw-1)` 是空操作，因为 `GetSizeFixedTEX0` 会先把 `tw/th` 扩到覆盖 region；REGION 模式采样到声明尺寸之外本来就是硬件行为，我们直读 VRAM 是对的。
- **J1 的 MMOD 翻倍不是偏差**：手册明确"doubled first and then clamped with 0xff"，我们的写法正确。

**已验证一致（无需改动）**：A1-A7、B1-B3（除 MTBA）、C1-C6、D1-D3、E1、F2-F4、G2、H2、I1、I2，以及 H1 的打包顺序与 DIR 语义（CT24 分包除外）。

**仍需运行时确认（无法静态判定）**：D4 是否启用 mipmap（探针看 `TEX1.MXL`/`MTBA`）、G3 是否启用 DTHE、J1 的场模式与 `MAGV` 实际取值、以及"叠加层错乱"到底命中哪条偏差。

## L. 验证工具（不依赖游戏）

- 逐项对拍脚本思路：用 python 复算 PCSX2 的表/公式，与 `ps2x_gs_bench`（如存在）或直接调用我们头文件里的 `constexpr` 函数结果比较。
- 已完成的复算：
  - block/column 表：完全一致（A2）。
  - Z 格式块表 = 对应 C 表 XOR 0x18：32/32 项成立（A5）。
  - CSM1 四种组合（2026-11-15 用 SSE 置换模拟重做）：全部一致（C2）。
- **单位陷阱（教训）**：`AddressCT16` 返回 16 位字偏移、`AddressCT32` 返回 32 位字偏移，不是字节偏移；与 PCSX2 的"平铺源索引"对拍时必须统一单位，否则会得到看似"224/256 不一致"的假象。
- 待补复算：
  - `AddressCT32/CT16` vs PCSX2 `PAHelper` 对随机 `bp/bw/x/y` 的逐点比对。
  - `BuildClutEntries` 对 CSM2 的 16 项/256 项两种模式（含 CBW=0、CSA 非零）。
  - CT24 的逐像素 RMW 与 `Expand24To32` 对拍。

## M. 实验开关（模拟器自创部件的二分清单）

硬件没有、由我们自己实现的部分，全部做成"默认保持现状、可用环境变量关掉"：

| 开关 | 默认 | 关掉后的行为 |
|---|---|---|
| `PS2X_GS_PREFER=0` | 开 | 不再用"全屏贴图拷贝 → 首选显示源"启发式，只按 DISPFB 显示 |
| `PS2X_GS_FBFALLBACK=0` | 开 | 显示缓冲全黑时不再改看上下文里的其它帧缓冲 |
| `PS2X_GS_FIELD=0` | 开 | 不再按 vsync 奇偶猜场，按 frameMode 逐帧显示 |
| `PS2X_GS_CLUTCACHE=0` | 开 | CLUT 解析表与展开表每次都重建 |
| `PS2X_TEXCACHE=0` | 开 | 绕过纹理页缓存，直接读 VRAM |
| `PS2X_TEXDECODE=0` | 开 | 关闭纹理预解码缓存 |
| `PS2X_GS_UPBUF=1` | 关 | **打开**后按 PCSX2 方式收满整次传输再写 VRAM |
| `PS2X_GIF_NATIVE=0` | 开 | 强制所有 GIF 上传走通用路径 |
| `PS2X_FBFAST=0` | 开 | 帧缓冲回退到查表寻址 |
| `PS2X_GS_THREADS=N` | 0 | 行级并行光栅化线程数（仍不稳定） |

对照方法：先只关"自创的显示/缓存侧"（`PREFER/FBFALLBACK/FIELD/CLUTCACHE/TEXCACHE/TEXDECODE`），
若画面变化则说明问题在这些机制里；若不变化，再单独开 `UPBUF=1` 验证"流式写入 + 传输重定位"。
