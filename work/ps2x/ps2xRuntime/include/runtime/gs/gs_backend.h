#pragma once

#include "runtime/gs/gs_types.h"

#include <cstdint>
#include <vector>

// 渲染后端能力清单。GS 前端口径一致，差异只在后端的实现程度，
// 用于选择路径和记录对拍时的预期差异（M1 第 4 步）。
struct GsBackendCapabilities
{
    const char *name = "cpu";
    bool textured = true;        // 纹理采样（含调色板查表）
    bool paletted = true;        // PSMT4/8 调色板纹理
    bool blending = true;        // ALPHA 寄存器混合
    bool alphaTest = true;       // TEST.ATST
    bool fog = true;             // FOGCOL / 顶点 fog
    bool depthTest = true;       // ZBUF 深度测试
    bool directPresent = false;  // true: 渲染结果可直接上屏，无需宿主 readback
};

class GSRasterBackend
{
public:
    virtual ~GSRasterBackend() = default;

    virtual GsBackendCapabilities Capabilities() const = 0;

    virtual void Initialize(uint8_t *vram, uint32_t vramSize) = 0;
    virtual void Reset() = 0;

    virtual void Submit(const GSPrimitiveBatch &batch) = 0;
    virtual void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) = 0;

    virtual void BeginTransfer(const GSTransferCommand &command) = 0;
    virtual void UploadImage(const uint8_t *data, uint32_t sizeBytes) = 0;

    virtual void Flush() = 0;
    virtual void TextureFlush() = 0;
    virtual void Sync(GSSyncReason reason) = 0;
    virtual PresentationFrame Present(const GSPresentationRequest &request) = 0;

    // 游戏线程在"翻页"（FRAME 寄存器的 fbp 变化）时调用，时间点在命令流里。
    // GPU 后端用它把上屏拷贝插进队列，取到的是完整一帧，而不是画到一半的缓冲。
    virtual void OnFrameFlip(uint64_t vsyncTick) { (void)vsyncTick; }

    virtual bool ClearFramebuffer(const GSContext &context, uint32_t rgba) = 0;
    virtual uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) = 0;

    virtual uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const = 0;
    virtual void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) = 0;
    virtual void SnapshotVram(std::vector<uint8_t> &out) const = 0;
    virtual GSTransferSnapshot GetTransferSnapshot() const = 0;
};
