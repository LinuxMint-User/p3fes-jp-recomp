#ifndef PS2_AUDIO_ADX_H
#define PS2_AUDIO_ADX_H

#include <cstddef>
#include <cstdint>

// CRI ADX（4-bit ADPCM）解码器接口。
namespace ps2_adx
{
    struct Info
    {
        uint32_t dataOffset = 0u;
        uint32_t sampleRate = 0u;
        uint32_t channels = 0u;
        uint32_t frames = 0u; // 按帧（每声道一个样本）计
        int coeff[2] = {0, 0};
    };

    class Decoder
    {
    public:
        bool init(const uint8_t *data, size_t size);
        const Info &info() const;
        void reset();

        // 解码一个 18 字节块（单声道）到 32 个样本；历史状态按 channel 分开保存。
        void decodeBlock(const uint8_t *block, uint32_t channel, int16_t out[32]);

    private:
        Info m_info{};
        int32_t m_s1[2] = {0, 0};
        int32_t m_s2[2] = {0, 0};
    };
}

#endif
