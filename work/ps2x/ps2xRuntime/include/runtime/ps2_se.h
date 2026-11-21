#ifndef PS2_SE_H
#define PS2_SE_H

#include <cstdint>

// 宿主侧 SE（按键音效）播放引擎。
// 资源是 PS2 libsd 的 SE 音色库三件套：
//   HD = Vagi 采样索引（VAG 偏移 + 采样率），BD = SPU2 VAG ADPCM 数据，SQ = Sesq 音序。
// phase A 只做最小可用：一个音色库、note-on 单次播放、线性插值、无 ADSR。
//
// 线程模型：
//   loadBank/play/stopAll 在 EE 线程调用；
//   render 在 raylib 音频线程调用，内部不分配内存、不阻塞
//   （自旋锁用 try_lock，抢不到就直接输出静音）。
class PS2SeEngine
{
public:
    // 输出固定 48kHz 立体声（和宿主 AudioStream 一致）。
    static constexpr uint32_t kSampleRate = 48000;

    PS2SeEngine();
    ~PS2SeEngine();
    PS2SeEngine(const PS2SeEngine &) = delete;
    PS2SeEngine &operator=(const PS2SeEngine &) = delete;

    // 载入一个音色库（entry 为 SIF RPC 命令里的槽位号，COMSE = 0）。
    // 同一 entry 重复调用时直接返回已载入状态。
    bool loadBank(uint32_t entry, const char *hdPath, const char *bdPath, const char *sqPath);
    bool hasBank(uint32_t entry) const;

    // 从序列 seq 的起点开始播放第 track 条轨道（两者都是 0 起始索引）。
    // 越界、未载入或轨道为空时返回 false。
    bool play(uint32_t entry, uint32_t seq, uint32_t track);
    // 用音色库的第 0 号采样合成一条多音琶音并立即播放。
    // 用于确认/start 这类音：它们在 SE 数据里只有一条单音，真实的琶音是引擎侧
    // 用「采样基底 + 音高宏」派生的，数据里没有显式定义；这里按实测参数直接合成。
    // tunes 为每个音相对采样原始音高的半音数，onsetMs 为各音起点（毫秒），
    // noteMs 为每个音的发声时长（毫秒）；0 = 播完采样本身，各音尾音自然叠加。
    bool playArpeggio(uint32_t entry, const int8_t *tunes, const uint16_t *onsetMs, uint32_t count,
                      uint32_t noteMs);
    void stopAll();

    // 交错立体声 int16 输出。render 会先清零整个缓冲再混音。
    void render(int16_t *out, unsigned frames);

private:
    struct Impl;
    Impl *m_impl;
};

#endif
