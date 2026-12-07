#pragma once

#include "runtime/gs/gs_backend.h"

#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class GSCpuBackend;
struct GsGlRenderer;

// 一次 VRAM 写入（图像上传 / 局部复制）在 GL 目标纹理里对应的像素块。
// 数据在游戏线程写 VRAM 的那一刻就解码成 RGBA8 随命令带走，
// 渲染线程不再回读实时 VRAM——否则会读到下一帧写了一半的内容（半帧/撕裂）。
struct GsRegionUpload
{
    uint32_t fbp = 0u; // DBP >> 5（2048 字页面）
    uint32_t fbw = 1u; // DBW
    uint8_t psm = 0u;  // DPSM
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    // 没有同名 target 时是否允许新建（仅帧缓冲格式 + 足够大的区域）。
    bool createTarget = false;
    std::vector<uint8_t> rgba; // w*h*4
};

// 直接上屏用的 GL 呈现视图：textureId 是渲染 target，[x,y,w,h] 为显示区域。
struct GsGpuPresentView
{
    unsigned int textureId = 0u;
    int textureWidth = 0;
    int textureHeight = 0;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

// [EXPERIMENT] GPU 光栅化后端。**原型，非成品，仅作行为参考**（见 docs/路线B-大纲.md §12 第 0 步）。
//
// 目标平台是 PSV 的 OpenGL ES 2.0（SGX543MP4+ / GXM），因此：
//  - 本模块不允许出现任何 x86 专属指令或 intrinsics；
//  - GL 调用只能由持有上下文的渲染线程发出，而 GS 前端跑在游戏线程，
//    所以绘制命令先记录成队列，由渲染线程消费（后续阶段实现）。
//
// 当前阶段（2a）：命令队列 + 跨线程握手，像素仍由 CPU 后端产生并保持权威。
// present 只按 fbp 选 target、读回时机跨线程，这两点都是已知问题；
// 不在原型上逐条修，M1 第 1/2 步重写 present 与 target 管理。
class GSGpuBackend final : public GSRasterBackend
{
public:
    GsBackendCapabilities Capabilities() const override;
    // 队列里的一条 GS 命令。阶段 2b 起由渲染线程翻译成 GL 调用。
    struct Command
    {
        enum class Kind : uint8_t
        {
            Submit,
            UploadRegion,
            LoadClut,
            ClearFramebuffer,
            Present,
        };

        Kind kind = Kind::Submit;
        GSPrimitiveBatch batch{};
        GSTex0Reg tex0{};
        GSTexClutReg texclut{};
        GSContext context{};
        uint32_t clearColor = 0u;
        // Submit：本图元要采样的纹理在提交时的快照（游戏线程解码，渲染线程只上传）。
        bool hasTexture = false;
        uint64_t textureKey = 0u;
        std::shared_ptr<const std::vector<uint8_t>> texturePixels;
        uint32_t textureWidth = 0u;
        uint32_t textureHeight = 0u;
        bool textureLinear = false;
        uint8_t texturePsm = 0u;
        uint32_t textureCbp = 0u;
        uint8_t textureCpsm = 0u;
        uint8_t textureCsm = 0u;
        uint8_t textureCsa = 0u;
        // UploadRegion：VRAM 写入的像素快照。
        GsRegionUpload region{};
        // Present：GPU 成品帧 dump/上屏用（显示源帧 + 显示尺寸 + 读取原点 + vsync tick）。
        uint32_t presentFbp = 0u;
        GSFrameReg presentFrame{};
        uint32_t presentOriginX = 0u;
        uint32_t presentOriginY = 0u;
        uint32_t presentWidth = 0u;
        uint32_t presentHeight = 0u;
        uint64_t presentTick = 0u;
        // 本帧有命令因队列溢出被丢弃：GL 帧不完整，不能上屏。
        bool presentIncomplete = false;
        // Present：显示源区域在 Present 时刻的 VRAM 快照。
        // 仅在 GL 侧没有该 target（说明这一帧完全没有 GL 绘制）时用来兜底建 target。
        std::vector<uint8_t> presentSourcePixels;
        // 对拍用：CPU 权威成品帧，和 GPU 帧在同一时刻、同一命令里写出。
        std::vector<uint8_t> presentCpuPixels;
    };

    GSGpuBackend();
    ~GSGpuBackend() override;

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;

    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;
    void OnFrameFlip(uint64_t vsyncTick) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    // 本阶段已记录的绘制命令数（用于确认命令确实流经 GPU 后端）。
    uint64_t recordedPrimitiveCount() const { return m_recordedPrimitives; }

    // 渲染线程（主线程）调用：取走并执行当前排队的命令。
    // 阶段 2a 只做搬运与计数，阶段 2b 在这里翻译成 GL 调用。
    uint32_t ExecutePendingCommands();

    // 渲染线程（主线程）调用：取走最近一次 Present 的 GL 呈现视图（直接上屏用）。
    bool TakePresentedTexture(GsGpuPresentView &out);

    uint64_t executedCommandCount() const { return m_executedCommands; }

private:
    void Enqueue(Command &&command);
    // 游戏线程：把一块刚写进 VRAM 的目标区域解码成 RGBA8 并入队。
    void QueueRegionUpload(uint32_t dbp, uint32_t dbw, uint8_t dpsm,
                           int x, int y, int w, int h, bool createTarget);
    // Submit 时把 CPU 已解码好的纹理拷成一份不可变快照（按 slot+serial 复用）。
    bool SnapshotTexture(const GSContext &context, const GSTex0Reg &tex0, const GSTexaReg &texa,
                         int width, int height, uint64_t &keyOut,
                         std::shared_ptr<const std::vector<uint8_t>> &pixelsOut,
                         uint32_t &outWidth, uint32_t &outHeight);

    std::unique_ptr<GSCpuBackend> m_cpu;
    // CPU 参考后端是否完整光栅化（对拍用）。默认关闭：光栅化只由 GL 执行，
    // CPU 只保留 VRAM / 传输跟踪，供游戏回读。
    bool m_cpuReference = false;
    uint8_t *m_vram = nullptr;
    uint32_t m_vramSize = 0u;
    // 只有在渲染线程（主线程）第一次执行命令时才创建，避免在无 GL 上下文时初始化。
    std::unique_ptr<GsGlRenderer> m_gl;
    uint64_t m_recordedPrimitives = 0u;
    uint64_t m_executedCommands = 0u;
    std::mutex m_queueMutex;
    std::deque<Command> m_queue;
    std::deque<Command> m_renderQueue;
    // 自上次 Present 以来是否发生过队列溢出（丢命令）。
    bool m_frameDropped = false;
    // 队列溢出的次数（诊断用）。
    uint64_t m_droppedFrames = 0u;
    // 队列里命令携带的像素数据总量（纹理/区域快照），用于避免渲染线程落后时内存无界增长。
    uint64_t m_queuedBytes = 0u;
    // 已计入 m_queuedBytes 的纹理快照（按 shared_ptr 身份去重）：同一条纹理被多条
    // Submit 引用时只计一次，否则 512² 纹理在第 256 条就会误触 256MB 上限。
    std::unordered_set<const void *> m_countedTextures;
    // 诊断：上次统计窗口内的队列峰值与丢弃原因（条数 / 字节）。
    size_t m_peakQueueDepth = 0u;
    uint64_t m_peakQueuedBytes = 0u;
    uint64_t m_droppedByCount = 0u;
    uint64_t m_droppedByBytes = 0u;
    // 当前传输命令（游戏线程）。用于在传输完成时把目标区域快照入队。
    GSTransferCommand m_transfer{};
    bool m_transferActive = false;
    // 纹理快照缓存（只在游戏线程访问）。命令持有 shared_ptr，淘汰不会悬空。
    std::unordered_map<uint64_t, std::shared_ptr<const std::vector<uint8_t>>> m_textureSnapshots;
    std::deque<uint64_t> m_textureSnapshotOrder;

    // 上屏拷贝必须发生在翻页那一刻（见 OnFrameFlip）：Present 只缓存描述，
    // 由游戏线程在命令流的帧边界处入队。
    std::mutex m_flipMutex;
    Command m_cachedPresent{};
    bool m_hasCachedPresent = false;
    // 翻页路径实际入队过多少次（>0 表示宿主路径不再上屏）。
    uint64_t m_flipSerial = 0u;
    // 上一次翻页上屏对应的 vsync 场号（同一场只上屏一次）。
    uint64_t m_lastFlipTick = ~0ull;
};

// 按环境变量 PS2X_GS_BACKEND=cpu|gl|auto 选择后端（gpu 为 gl 的旧名，保留兼容）；
// 默认 cpu；auto 在桌面选 gl、在 Vita 选 cpu。
std::unique_ptr<GSRasterBackend> CreateGsRasterBackend();

// 供主线程（持有 GL 上下文的渲染循环）调用；未启用 GPU 后端时返回 0。
uint32_t ExecuteGsGpuPendingCommands();

// 供主线程调用：若开启 PS2X_GS_GPU_DISPLAY 且已有成品帧，返回直接上屏的 GL 纹理视图。
bool CopyGsGpuPresentedTexture(GsGpuPresentView &out);
