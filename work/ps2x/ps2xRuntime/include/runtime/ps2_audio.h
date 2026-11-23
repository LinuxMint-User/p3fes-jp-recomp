#ifndef PS2_AUDIO_H
#define PS2_AUDIO_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

class PS2AudioBackend
{
public:
    PS2AudioBackend();
    ~PS2AudioBackend();

    // 记录 EE 主存基址，供音频侧探针读取游戏内存（不走 VAG 传输时也能读）。
    void attachMemory(const uint8_t *rdram);
    void onVagTransfer(const uint8_t *rdram, uint32_t srcAddr, uint32_t sizeBytes);
    void onVagTransferFromBuffer(const uint8_t *data, uint32_t sizeBytes, uint32_t keyAddr);
    void onSoundCommand(uint32_t sid, uint32_t rpcNum,
                        const uint8_t *sendBuf, uint32_t sendSize,
                        uint8_t *recvBuf, uint32_t recvSize);

    void play(uint32_t sampleAddr, float pitch = 1.0f, float volume = 1.0f,
              uint32_t voiceIndex = 0xFFFFFFFFu);
    void stop(uint32_t voiceId);
    void stopAll();
    void setAudioReady(bool ready) { m_audioReady = ready; }

    // PSS/SFD 里的私有音频流（CRI ADX）由宿主直接解码播放。
    // 只取第一条音频流，直到 reset() 为止。
    void feedMovieAdx(uint8_t streamId, const uint8_t *data, size_t size);
    void resetMovieAdx();
    // guest 自解链产出的 PCM 直接入队播放（实验：宿主只搬两端）。
    void feedMoviePcm(const int16_t *pcm, size_t frames, uint32_t sampleRate, uint32_t channels);

    // 光盘流里的 BGM（bgm.cvm 中的 ADX）：整首压缩数据驻留内存，由音频回调按需解码。
    void startBgmAdx(const char *key, uint64_t fileOffset, std::vector<uint8_t> &&adxBytes);
    // 停掉当前 BGM。ticks = 0 表示从 ACSSND 句柄 +0xA8 动态读取淡出时长，
    // 读不到时回退 10 tick；非 0 则按调用方给的值。
    void stopBgmAdx(uint32_t ticks = 0u);

private:
    struct DecodedSample
    {
        std::vector<int16_t> pcm;
        uint32_t sampleRate = 44100;
    };

    struct Impl;
    std::unique_ptr<Impl> m_impl;
    bool m_audioReady = false;
    uint32_t m_mostRecentSampleKey = 0;
    std::vector<DecodedSample> m_loadOrderSamples;
    std::vector<uint32_t> m_loadOrderSampleKeys;
    std::unordered_map<uint32_t, DecodedSample> m_sampleBank;
    std::mutex m_mutex;

    void playDecodedSample(uint32_t sampleKey, DecodedSample &sample, float pitch, float volume,
                          bool isBgm = false);
    void pruneFinishedSounds();
};

// 给 MPEG 解复用器用的免 runtime 指针入口（内部转发到唯一后端实例）。
namespace ps2x
{
    namespace movie_audio
    {
        void feed(uint8_t streamId, const uint8_t *data, size_t size);
        void reset();
        // guest 已解好的 PCM（16 bit，交错）。
        void feedPcm(const int16_t *pcm, size_t frames, uint32_t sampleRate, uint32_t channels);
    }

    namespace bgm_audio
    {
        // 校验 p 处是否是 ADX 头；成功时返回整首（含头）的字节数。
        bool probeAdx(const uint8_t *header, size_t avail, uint64_t *totalBytes);
        // 整首 ADX 数据（从文件头开始）交给后端播放。
        void startAdx(const char *key, uint64_t fileOffset, std::vector<uint8_t> &&adxBytes);
        void stop();
    }
}

#endif
