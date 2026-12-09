#ifndef PS2_GS_COMMON_H
#define PS2_GS_COMMON_H

#include "runtime/gs/gs_types.h"
#include <atomic>
#include <cstdint>

namespace GSInternal
{
// [PROBE] 纹理上传累计量（字节 / 次数）。EE 调度器按场打印增量，
// 用来判断进入 3D 场景后上传是否停滞（即是否被 EE 侧阻塞）。
inline std::atomic<uint64_t> &GsUploadBytes()
{
    static std::atomic<uint64_t> value{0ull};
    return value;
}

inline std::atomic<uint64_t> &GsUploadCount()
{
    static std::atomic<uint64_t> value{0ull};
    return value;
}

static inline uint32_t bitsPerPixel(uint8_t psm)
{
    switch (psm)
    {
    case GS_PSM_CT32:
    case GS_PSM_Z32:
        return 32;
    case GS_PSM_CT24:
    case GS_PSM_Z24:
        return 32;
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return 16;
    case GS_PSM_T8:
    case GS_PSM_T8H:
        return 8;
    case GS_PSM_T4:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        return 4;
    default:
        return 32;
    }
}

static inline uint32_t fbStride(uint32_t fbw, uint8_t psm)
{
    uint32_t pixelsPerRow = fbw * 64u;
    return pixelsPerRow * (bitsPerPixel(psm) / 8u);
}

static inline uint32_t framePageBaseToBlock(uint32_t fbp)
{
    return fbp << 5u;
}

static inline int clampInt(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint8_t clampU8(int v)
{
    if (v < 0) return 0;
    if (v > 255) return 255;
    return static_cast<uint8_t>(v);
}
}

#endif
