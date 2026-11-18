#pragma once

#include "runtime/gs/gs_backend.h"

#include <deque>
#include <memory>
#include <mutex>

class GSCpuBackend;
struct GsGlRenderer;

// VRAM 写入区域（图像上传 / 局部复制）。GPU 后端在下次绘制前把对应 target
// 从 VRAM 重新上传这一段，避免 GL 侧目标帧缓冲与 VRAM 脱节。
struct GsDirtyRegion
{
    uint32_t base = 0u; // BITBLTBUF.DBP（block）
    uint32_t bw = 1u;   // BITBLTBUF.DBW
    uint8_t psm = 0u;   // BITBLTBUF.DPSM
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    bool all = false; // 脏区过多时退化为"所有 target 全量重传"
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
        // 本帧之前累积的 VRAM 脏区，在消费命令时按顺序回灌到 GL target。
        std::vector<GsDirtyRegion> dirty;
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
    std::vector<GsDirtyRegion> TakeDirtyRegions();

    std::unique_ptr<GSCpuBackend> m_cpu;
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
    std::mutex m_dirtyMutex;
    std::vector<GsDirtyRegion> m_dirtyRegions;
};

// 按环境变量 PS2X_GS_BACKEND=cpu|gl|auto 选择后端（gpu 为 gl 的旧名，保留兼容）；
// 默认 cpu；auto 在桌面选 gl、在 Vita 选 cpu。
std::unique_ptr<GSRasterBackend> CreateGsRasterBackend();

// 供主线程（持有 GL 上下文的渲染循环）调用；未启用 GPU 后端时返回 0。
uint32_t ExecuteGsGpuPendingCommands();

// 供主线程调用：若开启 PS2X_GS_GPU_DISPLAY 且已有成品帧，返回直接上屏的 GL 纹理视图。
bool CopyGsGpuPresentedTexture(GsGpuPresentView &out);
