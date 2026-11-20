#include "runtime/ps2_audio_adx.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

// 与 FFmpeg 的 adxdec.c 同源算法：
//  - 18 字节一块，2 字节大端量化步长 + 16 字节共 32 个 4-bit 有符号残差
//  - 二阶 LPC，系数由头里的 highpass cutoff 与采样率算出（COEFF_BITS = 12）
//  - 立体声时按块交替存放（ch0 18 字节、ch1 18 字节）
namespace
{
    constexpr uint32_t kBlockSize = 18u;
    constexpr uint32_t kBlockSamples = 32u;
    constexpr int kCoeffBits = 12;

    inline uint16_t readBE16(const uint8_t *p)
    {
        return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
    }

    inline uint32_t readBE32(const uint8_t *p)
    {
        return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
    }

    inline int16_t clipInt16(int32_t v)
    {
        if (v < -32768)
            return -32768;
        if (v > 32767)
            return 32767;
        return static_cast<int16_t>(v);
    }

    // 与 ffmpeg adxdec 的 ff_adx_calculate_coeffs 一致。
    void calculateCoeffs(int cutoff, int sampleRate, int *coeff)
    {
        const double a = M_SQRT2 - std::cos(2.0 * M_PI * cutoff / sampleRate);
        const double b = M_SQRT2 - 1.0;
        const double c = (a - std::sqrt((a + b) * (a - b))) / b;
        coeff[0] = static_cast<int>(std::lround(2.0 * c * (1 << kCoeffBits)));
        coeff[1] = static_cast<int>(std::lround(-(c * c) * (1 << kCoeffBits)));
    }
}

namespace ps2_adx
{
    bool Decoder::init(const uint8_t *data, size_t size)
    {
        if (!data || size < 24u)
            return false;
        if (readBE16(data) != 0x8000u)
            return false;
        const uint32_t offset = static_cast<uint32_t>(readBE16(data + 2u)) + 4u;
        if (offset > size)
            return false;
        if (data[4] != 3u || data[5] != kBlockSize || data[6] != 4u)
            return false;

        const uint32_t channels = data[7];
        const uint32_t sampleRate = readBE32(data + 8u);
        if (channels == 0u || channels > 2u || sampleRate == 0u)
            return false;

        m_info.dataOffset = offset;
        m_info.channels = channels;
        m_info.sampleRate = sampleRate;
        m_info.frames = readBE32(data + 0x0cu);
        calculateCoeffs(readBE16(data + 0x10u), static_cast<int>(sampleRate), m_info.coeff);
        reset();
        return true;
    }

    const Info &Decoder::info() const
    {
        return m_info;
    }

    void Decoder::reset()
    {
        std::memset(m_s1, 0, sizeof(m_s1));
        std::memset(m_s2, 0, sizeof(m_s2));
    }

    void Decoder::decodeBlock(const uint8_t *block, uint32_t channel, int16_t out[32])
    {
        if (channel >= m_info.channels)
            return;

        int32_t s1 = m_s1[channel];
        int32_t s2 = m_s2[channel];
        const int32_t scale = static_cast<int32_t>(readBE16(block));
        if ((scale & 0x8000) != 0)
        {
            // 结束标记块：按静音处理，历史保持。
            std::memset(out, 0, kBlockSamples * sizeof(int16_t));
            return;
        }

        for (uint32_t i = 0; i < kBlockSamples; ++i)
        {
            const uint8_t byte = block[2u + i / 2u];
            const uint8_t nibble = (i & 1u) ? static_cast<uint8_t>(byte & 0x0Fu) : static_cast<uint8_t>(byte >> 4);
            int32_t d = nibble;
            if (d >= 8)
                d -= 16;

            const int32_t s0 = d * scale + ((m_info.coeff[0] * s1 + m_info.coeff[1] * s2) >> kCoeffBits);
            out[i] = clipInt16(s0);
            s2 = s1;
            s1 = out[i];
        }

        m_s1[channel] = s1;
        m_s2[channel] = s2;
    }
}
