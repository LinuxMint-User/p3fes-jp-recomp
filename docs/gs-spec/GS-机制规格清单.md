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

### GS-A6 越界/回绕 ⚠️
- 像素坐标不做隐式裁剪：x 超出页宽会进入下一页（由 `bwPg` 决定行步进），y 超出页高同理；最终地址对 4 MB 回绕。
- 纹理采样时的越界由 `CLAMP` 决定（见 D 节），**不是**由寻址层决定。
- 我们：`ps2_gs_memory.h:461-543` 的 `Address()` 对 x/y 取模（页内），页号不回绕，最终字节地址 `& (4MB-1)`。
- 待核对：CT24 的 `UnpackedBitWidth` 与"块内 24 位打包"假设是否与硬件一致（见 GS-A7）。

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
- TEX1：bit0-1 为 LOD 算法（0 = nearest，1 = bilinear，2-5 为 mipmap 组合），bit9 自动 mipmap，bit19-20 为 L，bit32-43 为 K。
- TEX2：`PSM/CBP/CPSM/CSM/CSA/CLD` 的子集，用于不改 TBP/TBW 只改格式/调色板。
- TEXFLUSH：写任意值都会**使纹理缓存失效**；在"新传输纹理 / 新 CLUT / 把 FB/ZB 当纹理"之后必须写。
- 出处：`docs/ps2-hw/gs-textures.html`。
- PCSX2：`GSState.cpp` 中 TEXFLUSH 处理（写 `TEX0` 缓存脏位）、`GSState.h` 的 `m_env.CTXT[].TEX0`。
- 我们：`gs_frontend.cpp` 解析 TEX0/1/2/TEXFLUSH；`gs_cpu_backend.cpp` 的 `TextureFlush()`（第 1590 行附近）。
- 状态：⚠️ 需核对"哪些寄存器写入会真正触发我们这边的失效"，尤其是 TEX2 合并语义与 TEXFLUSH 的调用点。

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

### GS-C2 CSM1 的源地址映射：32 位 CPSM ✅ / 16 位 CPSM 的 I8 ❌
- CSM1（`CSM=0`）：调色板在 VRAM 中的**入口顺序不是线性的**，且**四种组合各不相同**：
  | CPSM \ 索引 | T8（256 项） | T4（16 项） |
  |---|---|---|
  | CT32/CT24 | `clutTableT32I8` + `clutTableT32I4`（`GSClut.cpp:552-604`） | `clutTableT32I4`（`GSClut.cpp:565-604`） |
  | CT16/CT16S | **向量置换**（`GSClut.cpp:606-629`，无表） | `clutTableT16I4`（`GSClut.cpp:631-639`） |
- PCSX2：`GSClut.cpp:552-639`、`GSTables.cpp:215-245`。
- 我们：`gs_cpu_backend.cpp:665-670`（`swizzleClutIndexCSM1`，交换地址 bit3/bit4）+ `BuildClutEntries`（第 1514-1545 行）用 `(x = s & 15, y = s >> 4)` 再走标准页/块 swizzle。**四种组合共用同一个映射**。
- ✅ 验证（CT32/T8）：对 256 个入口用 python 复算
  - PCSX2：`s = clutTableT32I8[(i*16)&0x70] | (i*16 & 0x80) + clutTableT32I4[j]`
  - 我们：`s' = swap_bit3_bit4(entry)` → `AddressCT32(bp, bw=1, x=s'&15, y=s'>>4)`
  - 结果：**256/256 一致**。
- ✅ 验证（CT32/T4）：我们映射出的 16 个源偏移为 `0,1,4,5,8,9,12,13,2,3,6,7,10,11,14,15`，与 `clutTableT32I4` **16/16 一致**。
- ✅ 验证（CT16/T4）：我们得到 `0,2,8,10,16,18,24,26,4,6,12,14,20,22,28,30`，与 `clutTableT16I4` **16/16 一致**。
- ❌ **验证（CT16/T8）：224/256 不一致**。按 PCSX2 `WriteCLUT_T16_I8_CSM1` 的向量置换逐位模拟，正确映射为：
  ```
  x = (e & 1) | ((e & 2) << 1) | (e & 8) | ((e & 16) >> 3)
  y = ((e & 4) >> 2) | ((e & 0x20) >> 4) | ((e & 0x40) >> 4) | ((e & 0x80) >> 4)
  ```
  （即 x 的 bit0/1/2/3 = e 的 bit0/4/1/3；y 的 bit0/1/2/3 = e 的 bit2/5/6/7）
  我们的 `swap bit3/4` 只在前 16 项的部分位模式上巧合相同。
- 影响：**CPSM 为 CT16/CT16S 且 PSM 为 T8/T8H 的调色板纹理会整张取错颜色**（颜色错位 → 页级色块）。是否命中本项目的叠加层，需要用探针确认（`[clut] ... cpsm=0x02 csm=0 psm=0x13`）。
- 结论：这是一条**已证实的功能偏差**，等审计阶段统一修（不在本阶段改代码）。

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

### GS-D1 坐标来源 ⚠️
- `ST`（S/T 为 32 位浮点，低 8 位截断）配 `Q` 做透视校正：`U = S/Q * TW`，`V = T/Q * TH`（TW/TH 为像素尺寸）。
- `UV`（U/V 各 10 位整数 + 4 位小数，即 10.4 定点）直接给纹素坐标，不做透视校正。
- PRIM.FST 决定本图元用 ST 还是 UV。
- 出处：`docs/ps2-hw/gs-textures.html`、`gs-vertex-attributes.html`。
- PCSX2：`GSDrawScanline.cpp:278-310`（FST 分支）、`GSState.cpp` 顶点处理。
- 我们：`gs_cpu_backend.cpp` 中 `fixedU/fixedV` 的生成（第 3100 行附近）与 `GSDrawState` 的 `s/t/q/u/v`。
- 状态：⚠️ 需核对 UV 的 4 位小数如何使用（是否 `U>>4` 取整、bilinear 用低 4 位做权重）。

### GS-D2 尺寸与 wrap ⚠️
- 纹理宽高 = `min(2^TW, 1024)` / `min(2^TH, 1024)`；TW/TH 允许大于实际内容。
- `CLAMP`：U/V 各自的 wrap 模式 0 = REPEAT，1 = CLAMP，2 = REGION_REPEAT，3 = REGION_CLAMP；min/max 为 10 位（带 4 位小数）。
- 出处：`docs/ps2-hw/gs-register-list.html`（CLAMP 位域）。
- PCSX2：`GSDrawScanline.cpp` 中 `wrap`/`min`/`max` 处理（搜索 `CLAMP` / `wrap`）。
- 我们：`gs_cpu_backend.cpp:2318-2380`（`t.wrapU/wrapV/minU/maxU/minV/maxV`）、`wrapTextureCoordinate`（第 480 行）。
- 状态：⚠️ 需逐模式核对 REGION_REPEAT 的模运算基（PCSX2 用 `(u & mask) | min` 还是 `min + ((u-min) % (max-min+1))`）。

### GS-D3 双线性 ⚠️
- 仅当 TEX1 的 LOD 算法为 1（bilinear）时启用；4 个 tap 的权重来自纹素坐标低 4 位。
- 采样点相对纹素中心偏移 -0.5 texel（与 PC 不同，GS 以整数坐标为纹素中心）。
- PCSX2：`GSDrawScanline.cpp:1000-1100`（`u/v` 的 `-8`/`0x8000` 处理与 4 tap 查表）。
- 我们：`gs_cpu_backend.cpp:685-706`（`lerpRgba`）、第 1405 行按 `st.linearFilter` 分支。
- 状态：⚠️ 需核对 tap 取整规则与权重（特别是边界处是否先 wrap 再采样）。

### GS-D4 mipmap ⚠️
- TEX1 的 LOD 组合 + MIPTBP1/2；本项目的叠加层是否使用 mipmap 尚未确认。
- 状态：❓ 暂不投入，待确认游戏是否使用（探针 `[fsq]`/TEX1 打印 LOD）。

---

## E. 颜色计算

### GS-E1 纹理函数（TFX）与 TCC ⚠️
以 R 通道为例（G/B 同式，纹理采样值 `Rt`，顶点色 `Rv`，顶点 alpha `Av`，纹理 alpha `At`）：

| TFX | RGB（TCC=1） | RGB（TCC=0） | Alpha（TCC=1） | Alpha（TCC=0） |
|---|---|---|---|---|
| 0 Modulate | `(Rv*Rt)>>7` | 同 | `(Av*At)>>7` | `Av` |
| 1 Decal | `Rt` | 同 | `At` | `Av` |
| 2 Highlight | `((Rv*Rt)>>7)+Av` | 同 | `At+Av` | `Av` |
| 3 Highlight2 | 同 Highlight | 同 | `At` | `Av` |

- 出处：`docs/ps2-hw/gs-textures.html`（"Color function" 表）。
- PCSX2：`GSDrawScanline.cpp:1196-1279`（AlphaTFX / ColorTFX）。
- 我们：`gs_cpu_backend.cpp:625-662`（`applyTfx`）。
- 状态：⚠️ 我们的 `out.a = textureHasAlpha ? ta : va` 与表中 `TCC=0` 一致；但 Highlight 的 alpha 加法（`ta+va`）与 RGB 的 `+Av` 需逐条对拍，且注意 9 位中间值不提前 clamp。

### GS-E2 alpha 的数值域 ❗重要
- GS 内部把 alpha 当 **9 位**处理；纹理 alpha / 顶点 alpha 在调制时是 0..128 域，混合公式里的 `C` 也是 0..128。
- ps2tek 明确写："Internally, alpha-blending treats each color component as 9-bit"（`gs-alpha-blending.html`）。
- PCSX2：`GSDrawScanline.cpp` 的 `mix16` / `modulate16<1>` / `srl16<7>` 用法；`GSVector4i::modulate16` 定义在 `GSVector4i.h`。
- 我们：`gs_cpu_backend.cpp:631-658`（`>>7`）与第 2185-2200 行（混合 `>>7`）。
- 状态：⚠️ 需确认我们是否把 0..255 的 alpha 直接当 0..128 用；这是"发白/发黑"类问题的常见根因。

### GS-E3 FOG ⚠️
- `FOG=F`（0..255）：`C = (C * (255-F) + FOGCOL * F) / 255`，只作用于 RGB，alpha 不变。
- 出处：`docs/ps2-hw/gs-fog.html`。
- PCSX2：`GSDrawScanline.cpp:1282-1300`（`lerp16<0>` 插值）。
- 我们：`gs_cpu_backend.cpp:3380` 附近（`fog` 插值）与第 830 行 `lerpChannel`。
- 状态：⚠️ 需核对插值的舍入（`(a*(255-f)+b*f)/255` vs `(a*(256-f)+b*f)>>8`）。

---

## F. 像素测试与写掩码

### GS-F1 SCISSOR ⚠️
- 11 位无符号矩形；落在矩形外的像素**直接丢弃**（不写 FB/ZB）。
- 出处：`docs/ps2-hw/gs-tests-pixel-control.html`。
- 我们：`gs_cpu_backend.cpp:2931-2934`、`3163-3166`（把绘制范围 clamp 到 scissor）。
- 状态：⚠️ 我们的实现是"clamp 包围盒"，而不是"逐像素测试"；对凸三角形两者等价，但**图元跨越 scissor 边界时包围盒 clamp 不会改变三角形的边**（仍是正确裁剪，因为只画落在矩形内的像素）。需要确认 `clampInt(x0,...)` 之后的重建逻辑没有把三角形变形。

### GS-F2 TEST（alpha/dest-alpha/depth）⚠️
- ALPHA test：方法 0-7（NEVER/ALWAYS/LESS/LEQUAL/EQUAL/GEQUAL/GREATER/NEQUAL），AFB 决定失败时写 FB/ZB/RGB 的哪一种。
- DEST alpha test：CT32 测 alpha bit7，CT16 测唯一 alpha 位，CT24 全部通过。
- Depth test：GEQUAL / GREATER，仅当 ZTE=1；ZTE=0 时不做深度测试但**仍可写 Z**（由 ZBUF.ZMSK 决定）。
- 出处：`docs/ps2-hw/gs-tests-pixel-control.html`。
- PCSX2：`GSDrawScanline.cpp:1252-1255`（`TestAlpha`）、`1352-1380`（WriteMask）、`GSRendererSW.cpp` 的 `TestAlpha` 实现。
- 我们：`gs_cpu_backend.cpp` 中 test 分支（第 2900 行附近、`TestAlpha` 等价逻辑）。
- 状态：⚠️ 需逐方法对拍；特别是 AFB 的 4 种失败写行为与 DEST alpha 的位选择。

### GS-F3 FBMSK ⚠️
- `final = (final & ~FBMSK) | (old & FBMSK)`，在**格式转换之前**应用（即 bit 级掩码，不是字节级）。
- 出处：`docs/ps2-hw/gs-frame-and-zbuffer.html`。
- PCSX2：`GSDrawScanline.cpp:1240-1245`（`fm = global.fm`）、写回时 `blend` 掩码。
- 我们：搜索 `fbmsk`（`gs_cpu_backend.cpp`）。
- 状态：⚠️ 需确认我们是在 32 位域做掩码再转 CT16，还是先转再掩码（后者会错）。

### GS-F4 FBA / alpha 输出 ⚠️
- `FBA=1` 时 alpha 参与写回（并按 FBMSK 掩码）；`FBA=0` 时 alpha 强制为 1（CT32 为 0x80/0xFF？）——需以 PCSX2 为准。
- 状态：❓ PCSX2 的处理位置待定位（`GSDrawScanline.cpp` 的 `fba` / `fwrite` 分支）。

---

## G. Alpha 混合

### GS-G1 公式 ⚠️
- `Output = (((A - B) * C) >> 7) + D`，A/B/D 为颜色，C 为 alpha（0..128）。
- ALPHA 寄存器四位选择子：0 = 源（Cs），1 = 目标（Cd），2 = 0，3 = 保留。
- 9 位中间值，最后按 COLCLAMP 处理：COLCLAMP=1 → 负值取 0、≥0x100 取 0xFF；COLCLAMP=0 → 直接 `& 0xFF`。
- 出处：`docs/ps2-hw/gs-alpha-blending.html`。
- PCSX2：`GSRendererSW.cpp` 的 `AlphaBlend`；`GSDrawScanline.cpp` 的 `blend32` 路径（搜索 `ALPHA.A`）。
- 我们：`gs_cpu_backend.cpp:2185-2200`（`pick()` + `>>7` + `clampU8`）。
- 状态：⚠️ 三个疑点：① `C` 的域（0..128）；② 是否对 RGB 先扩展到 9 位再运算；③ COLCLAMP=0 时我们是否错误地 clamp 而不是 `& 0xFF`。

### GS-G2 ALPHA.FIX ⚠️
- `FIX` 为 8 位，选择子 = 2 时作为 C 使用。
- 状态：⚠️ 需确认我们是否直接用 `FIX`（0..255）而不是 `FIX>>1`（0..128）。

### GS-G3 DTHE（抖动）⚠️
- 4×4 Bayer 抖动矩阵，按像素坐标取；只影响最终 RGB 写回。
- 出处：`docs/ps2-hw/gs-register-list.html`、`gs-sfx-optimizations.html`。
- 我们：搜索 `dthe`。
- 状态：❓ 是否实现待查；叠加层错乱若与抖动有关，会表现为规律性噪点而非页级马赛克。

---

## H. 图像传输

### GS-H1 BITBLTBUF / TRXPOS / TRXREG / TRXDIR ✅
- `BITBLTBUF`：源/目标各自的 base（/64 字）、宽度（/64 像素）、格式。
- `TRXPOS`：源/目标的 `(X,Y)` 左上角；`DIR` 2 位（0 = GIF→VRAM，1 = VRAM→GIF，2 = VRAM→VRAM，3 = 停用）。
- `TRXREG`：宽、高（像素）。
- 坐标超过 2048 时按 `X = (X + width) % 2048` 回绕。
- VRAM→VRAM 时源/目标格式**必须同 bpp**。
- 出处：`docs/ps2-hw/gs-transfers.html`。
- PCSX2：`GSLocalMemory.cpp` 的 `WriteImage*` / `ReadImage*` / `m_readImageX`。
- 我们：`gs_frontend.cpp` 的传输解析 + `gs_cpu_backend.cpp` 的 `WriteImage/ReadImage`。
- 状态：⚠️ 需核对：① 传输时是否按**目标格式**的页/块布局写入；② GIF→VRAM 的像素打包顺序（尤其 T4 每字节 2 像素）；③ 部分传输（分包）时 `(x,y)` 的续接。

### GS-H2 LOCAL→LOCAL 与 FB 作纹理 ⚠️
- 传输会直接改写 VRAM；任何纹理缓存都必须因此失效。
- 状态：⚠️ 需审计 `TexturePageCache` 与 `m_clutGeneration` 的失效点，确认下列事件都触发失效：
  1. GIF→VRAM 传输
  2. VRAM→VRAM 传输
  3. 渲染写 FB（当 FB 与某纹理的页重叠时）
  4. TEXFLUSH
  5. CLUT 加载

---

## I. 纹理缓存（我们独有的实现，无硬件对应）

### GS-I1 页缓存 ⚠️
- 我们：`gs_texture_page_cache.h` + `gs_cpu_backend.cpp` 的 `PS2X_TEXCACHE` 开关、`TexturePageCache::Resolve`。
- 已知历史现象（低可信度）：开缓存时背景出现脏块，关缓存正常。
- 待审计：`Resolve` 的 key 是否包含"整页内容版本号"，以及所有写 VRAM 的路径是否都递增了版本号。
- 注意：**硬件没有页缓存**；这是我们为性能加的，正确性要求是"看起来与直接读 VRAM 完全一致"。

### GS-I2 解码缓存 / 调色板展开缓存 ⚠️
- 我们：`DecodedClutFor` / `m_clutGeneration` / `m_resolvedCluts` / 纹理解码缓存。
- 待审计：`m_clutGeneration` 是否在"任一 CLUT 相关寄存器或 VRAM 内容变化"时递增；解码缓存是否包含 TEXA/纹理页版本。

---

## J. 呈现（DISPFB/DISPLAY）

### GS-J1 显示源与放大 ⚠️
- `DISPFB` 给出来源 FB 的 base/宽度/格式；`DISPLAY` 给显示区域与放大；`PMODE` 决定电路 1/2 与 alpha 输出。
- 出处：`docs/ps2-hw/gs-frame-and-zbuffer.html`、`gs-register-list.html`。
- 我们：`gs_frontend.cpp` 的 `GSPresentationRequest`、`gs_cpu_backend.cpp` 的 `Present`。
- 状态：⚠️ 需核对 CT16 显示时的 alpha 处理与 `DISPLAY` 的 2 倍缩放（若有）。

---

## K. 审计计划（按优先级）

1. **页级马赛克**：A2/A3/A4 已核对一致 → 重点转向 D2（wrap）、H1（传输写入布局）、I1（页缓存失效）。
2. **死白/黑碎块**：C2/C3/C4（CLUT 源地址）、E1/E2（alpha 域）、F3（FBMSK 位级掩码）、G1（混合域）。
3. **背景正常、叠加层错**：优先看"同一 tbp 被多种 PSM 复用"时缓存 key 是否区分 PSM、TW/TH、CPSM/CSM/CSA、TEXA。

## L. 验证工具（不依赖游戏）

- 逐项对拍脚本思路：用 python 复算 PCSX2 的表/公式，与 `ps2x_gs_bench`（如存在）或直接调用我们头文件里的 `constexpr` 函数结果比较。
- 已完成的复算：
  - block/column 表：完全一致（A2）。
  - Z 格式块表 = 对应 C 表 XOR 0x18：32/32 项成立（A5）。
  - CSM1（CPSM=CT32，T8）：256/256 一致（C2）。
  - CSM1（CPSM=CT32，T4）：16/16 一致；CSM1（CPSM=CT16，T4）：16/16 一致（C2）。
  - CSM1（CPSM=CT16，T8）：**224/256 不一致（已确认偏差）**（C2）。
- 待补复算：
  - `AddressCT32/CT16` vs PCSX2 `PAHelper` 对随机 `bp/bw/x/y` 的逐点比对。
  - `BuildClutEntries` 对 CSM2 的 16 项/256 项两种模式。
  - CT24 的逐像素 RMW 与 `Expand24To32` 对拍。
