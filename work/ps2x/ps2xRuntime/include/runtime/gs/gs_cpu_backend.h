#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_texture_page_cache.h"

#include <array>
#include <mutex>
#include <vector>

class GSCpuBackend final : public GSRasterBackend
{
public:
    GSCpuBackend();

    GsBackendCapabilities Capabilities() const override;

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

    // [PROBE] TODO(remove) C-230：把进程级 present 计数暴露给 GPU 后端，便于把
    // [gpu:prim]（tick）与 [upw]（f）放到同一时钟上逐帧对齐。
    static uint64_t PresentCount();

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    // [EXPERIMENT] GPU 后端纹理上传用：
    // 把当前 VRAM 中的纹理解码成 RGBA8（直色纹理直接复用解码缓存；
    // 调色板纹理按当前 CLUT 展开，CLUT 变化时才重新展开）。
    // serial 是内容版本号，供 GL 纹理缓存判断是否需要重新上传。
    struct GpuTextureView
    {
        const uint8_t *rgba = nullptr;
        int width = 0;
        int height = 0;
        uint32_t slot = 0u;
        uint32_t serial = 0u;
    };
    bool AcquireGpuTexture(const GSContext &context,
                           const GSTex0Reg &tex,
                           const GSTexaReg &texa,
                           int width,
                           int height,
                           GpuTextureView &out);

private:
    void ResetUnlocked();
    void LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
    uint32_t ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const;
    uint32_t ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y);
    void WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);

    void DrawPrimitive(const GSPrimitiveBatch &batch);
    void DrawSprite(const GSPrimitiveBatch &batch);
    void DrawTriangle(const GSPrimitiveBatch &batch);
    void DrawLine(const GSPrimitiveBatch &batch);
    void WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog);
    uint32_t LookupCLUT(const GSDrawState &state, uint8_t index, uint8_t cpsm, uint8_t csm, uint8_t csa, uint8_t sourcePsm);

    void PerformLocalToLocalTransfer();
    void PerformLocalToHostTransfer();
    PresentationFrame PresentFromLocalMemory(const GSPresentationRequest &request);
    bool CopyFrameToHostRgba(const GSFrameReg &frame,
                             uint32_t width,
                             uint32_t height,
                             std::vector<uint8_t> &outPixels,
                             bool preserveAlpha,
                             bool useLocalMemoryLayout,
                             bool frameBaseIsPages,
                             uint32_t sourceOriginX,
                             uint32_t sourceOriginY) const;

    using WriteVramFunc = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    using ReadVramFunc = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);

    static constexpr size_t kPsmHandlerCount = 1u << 6u;
    mutable std::mutex m_mutex;
    uint8_t *m_vram = nullptr;
    uint32_t m_vramSize = 0;
    std::array<ReadVramFunc, kPsmHandlerCount> m_readVramFuncs{};
    std::array<WriteVramFunc, kPsmHandlerCount> m_writeVramFuncs{};
    std::array<uint16_t, 512> m_clut{};
    std::array<uint32_t, 2> m_clutCbp{};

    // 调色板解析：游戏把大量调色板常驻在 VRAM 里，绘制时只改 TEX0.CBP 而不重新 CP_LOAD，
    // 因此不能只认"最后一次 CP_LOAD"的那一份（会被中途别的调色板上传冲掉，整屏串色）。
    // 正确做法是按 (cbp,cpsm,csa) 从 VRAM 现场解析并缓存，VRAM 一有写入就失效。
    const uint16_t *ClutEntriesFor(const GSTex0Reg &tex);
    void FillClutSlot(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
    // 按 CSM1/CSM2 布局把 cbp 处的调色板解码进 out（256 项，CT32 时高低半字分置）。
    void BuildClutEntries(const GSTex0Reg &tex0, const GSTexClutReg *texclut, uint16_t *out);

    struct ResolvedClutKey
    {
        uint64_t generation = ~0ull;
        uint32_t cbp = ~0u;
        uint32_t cpsm = ~0u;
        uint32_t csa = ~0u;
        uint32_t psm = ~0u;
        bool operator==(const ResolvedClutKey &other) const
        {
            return generation == other.generation && cbp == other.cbp &&
                   cpsm == other.cpsm && csa == other.csa && psm == other.psm;
        }
    };
    struct ResolvedClutSlot
    {
        ResolvedClutKey key{};
        std::array<uint16_t, 512> entries{};
        bool valid = false;
    };
    static constexpr size_t kResolvedClutSlots = 4u;
    std::array<ResolvedClutSlot, kResolvedClutSlots> m_resolvedCluts{};
    uint32_t m_resolvedClutNext = 0u;
    uint64_t m_vramGeneration = 1u;
    // [EXPERIMENT] CLUT 解码缓存：把 索引->RGBA32 的换算提到图元级，逐像素只做一次查表。
    std::array<uint32_t, 512> m_decodedClut{};
    struct DecodedClutKey
    {
        uint32_t generation = 0xFFFFFFFFu;
        uint32_t cbp = 0xFFFFFFFFu;
        uint32_t cpsm = 0xFFFFFFFFu;
        uint32_t csm = 0xFFFFFFFFu;
        uint32_t csa = 0xFFFFFFFFu;
        uint32_t psm = 0xFFFFFFFFu;
        uint32_t ta0 = 0xFFFFFFFFu;
        uint32_t ta1 = 0xFFFFFFFFu;
        uint32_t aem = 0xFFFFFFFFu;
        bool operator==(const DecodedClutKey &other) const;
    } m_decodedClutKey;
    uint32_t m_clutGeneration = 1u;
    const uint32_t *DecodedClutFor(const GSTex0Reg &tex, const GSTexaReg &texa);
    GSMem::TexturePageCache m_texturePageCache;

    // [EXPERIMENT] 纹理预解码缓存：把 swizzle 解码 + CLUT 查表的工作从"每像素 4 次"
    // 降到"每张纹理一次"。调色板纹理缓存索引（CLUT 仍逐图元解码，支持调色板动画），
    // 直色纹理缓存最终 RGBA（TEXA 已应用，故 TEXA 进入键）。
    struct DecodedTextureKey
    {
        uint32_t tbp0 = 0xFFFFFFFFu;
        uint32_t tbw = 0xFFFFFFFFu;
        uint32_t cbp = 0xFFFFFFFFu;
        uint32_t cpsm = 0xFFFFFFFFu;
        uint32_t csm = 0xFFFFFFFFu;
        uint32_t csa = 0xFFFFFFFFu;
        uint32_t tw = 0xFFFFFFFFu;
        uint32_t th = 0xFFFFFFFFu;
        uint32_t psm = 0xFFFFFFFFu;
        uint32_t ta0 = 0xFFFFFFFFu;
        uint32_t ta1 = 0xFFFFFFFFu;
        uint32_t aem = 0xFFFFFFFFu;
        bool operator==(const DecodedTextureKey &other) const;
    };

    struct DecodedTexture
    {
        bool valid = false;
        DecodedTextureKey key{};
        uint32_t lastUse = 0u;
        uint32_t firstPage = 0u;
        uint32_t lastPage = 0u; // 不含
        int width = 0;
        int height = 0;
        bool paletted = false;
        // [EXPERIMENT] 内容版本号：每次重新解码/重新展开都会变化，供 GPU 纹理缓存使用。
        uint32_t serial = 0u;
        uint32_t clutGeneration = 0xFFFFFFFFu;
        std::vector<uint32_t> rgba;
        std::vector<uint8_t> indices;
        std::vector<uint8_t> gpuRgba;
    };

    static constexpr size_t kDecodedTextureCount = 32u;
    std::array<DecodedTexture, kDecodedTextureCount> m_decodedTextures{};
    uint32_t m_decodedTextureClock = 1u;
    const DecodedTexture *AcquireDecodedTexture(const GSTex0Reg &tex, const GSTexaReg &texa,
                                                int width, int height);
    void InvalidateDecodedTextures();
    void InvalidateDecodedTexturesOverlapping(uint32_t firstPage, uint32_t lastPage);

    GSTransferCommand m_transfer{};
    GSTransferSnapshot m_transferState{};
    std::vector<uint8_t> m_localToHostBuffer;
    size_t m_localToHostReadPos = 0;
    // 24 位上传的挂起字节：GIF 数据包恒为 16 字节整数倍，而一个 CT24 像素占 3 字节，
    // 每个包末尾会剩下 1~2 字节，必须留到下一个包继续拼，否则后续像素整体错位。
    uint8_t m_uploadPending[3] = {};
    uint8_t m_uploadPendingBytes = 0;
    // [EXPERIMENT] PS2X_GS_UPBUF=1：按 PCSX2 的方式先把整次传输收满再写 VRAM。
    // 默认关闭（保持原有的流式写入）。
    void UploadImageBytes(const uint8_t *data, uint32_t sizeBytes);
    std::vector<uint8_t> m_uploadBuffer;
    // [PROBE] PS2X_GS_TRXCHK=1：统计每次传输"声明字节数 vs 实收字节数 vs 已写像素"，
    // 用于判断 GIF→VRAM 这条通道是否在字节层面丢数据。
    uint64_t m_transferBytesReceived = 0u;
};
