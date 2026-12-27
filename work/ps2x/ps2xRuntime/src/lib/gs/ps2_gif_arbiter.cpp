#include "runtime/gs/ps2_gif_arbiter.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

GifArbiter::GifArbiter(ProcessPacketFn processFn)
    : m_processFn(std::move(processFn))
{
}

bool GifArbiter::isImagePacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes < 16u)
        return false;

    uint64_t tagLo = 0;
    std::memcpy(&tagLo, data, sizeof(tagLo));
    const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
    // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
    return flg == 2u || flg == 3u;
}

void GifArbiter::submit(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool path2DirectHl)
{
    if (!data || sizeBytes < 16 || !m_processFn)
        return;

    GifArbiterPacket pkt;
    pkt.pathId = pathId;
    pkt.path2DirectHl = (pathId == GifPathId::Path2) && path2DirectHl;
    pkt.path3Image = (pathId == GifPathId::Path3) && isImagePacket(data, sizeBytes);
    pkt.data.resize(sizeBytes);
    std::memcpy(pkt.data.data(), data, sizeBytes);
    m_queue.push_back(std::move(pkt));

    // [A/B] C-387：记录 GIF packet 的 submit 顺序，与 drain 顺序对照；默认关。
    static const bool s_orderProbe = []()
    {
        const char *v = std::getenv("PS2X_GS_GIFORDER");
        return v != nullptr && v[0] == '1';
    }();
    if (s_orderProbe)
    {
        static std::atomic<uint32_t> s_submitSeq{0u};
        const uint32_t seq = s_submitSeq.fetch_add(1u, std::memory_order_relaxed);
        if (seq < 2048u)
        {
            uint64_t lo = 0u, hi = 0u;
            if (sizeBytes >= 16u)
            {
                std::memcpy(&lo, data, sizeof(lo));
                std::memcpy(&hi, data + 8u, sizeof(hi));
            }
            std::printf("[giford] sub #%u path=%u p2hl=%u p3img=%u size=%u tag=%016llx/%016llx\n",
                        (unsigned)seq, (unsigned)pkt.pathId, (unsigned)pkt.path2DirectHl,
                        (unsigned)pkt.path3Image, (unsigned)sizeBytes,
                        (unsigned long long)lo, (unsigned long long)hi);
            std::fflush(stdout);
        }
    }
}

void GifArbiter::drain()
{
    if (!m_processFn)
        return;

    std::stable_sort(m_queue.begin(), m_queue.end(),
                     [](const GifArbiterPacket &a, const GifArbiterPacket &b)
                     {
                         // DIRECTHL cannot preempt PATH3 IMAGE transfers.
                         if (a.path2DirectHl != b.path2DirectHl || a.path3Image != b.path3Image)
                         {
                             if (a.path3Image && b.path2DirectHl)
                                 return true;
                             if (a.path2DirectHl && b.path3Image)
                                 return false;
                         }
                         return pathPriority(a.pathId) < pathPriority(b.pathId);
                     });

    // [PROBE] PS2X_GS_UPSRC_PROBE=1：C-345 drain 记录的 pkt.data 基址是 GS 实际读取的 host 指针；
    // submitGifPacket 的 host 是链组装缓冲，二者因 submit 的 memcpy 不同。TODO(remove)。
    static const bool s_upSrcProbe = []()
    {
        const char *v = std::getenv("PS2X_GS_UPSRC_PROBE");
        return v != nullptr && v[0] == '1';
    }();
    static const bool s_orderProbe = []()
    {
        const char *v = std::getenv("PS2X_GS_GIFORDER");
        return v != nullptr && v[0] == '1';
    }();
    for (size_t i = 0; i < m_queue.size(); ++i)
    {
        auto &pkt = m_queue[i];
        if (!pkt.data.empty())
        {
            if (s_orderProbe)
            {
                static std::atomic<uint32_t> s_drainSeq{0u};
                const uint32_t seq = s_drainSeq.fetch_add(1u, std::memory_order_relaxed);
                uint64_t lo = 0u, hi = 0u;
                if (pkt.data.size() >= 16u)
                {
                    std::memcpy(&lo, pkt.data.data(), sizeof(lo));
                    std::memcpy(&hi, pkt.data.data() + 8u, sizeof(hi));
                }
                std::printf("[giford] drn #%u path=%u p2hl=%u p3img=%u size=%u tag=%016llx/%016llx\n",
                            (unsigned)seq, (unsigned)pkt.pathId, (unsigned)pkt.path2DirectHl,
                            (unsigned)pkt.path3Image, (unsigned)pkt.data.size(),
                            (unsigned long long)lo, (unsigned long long)hi);
                std::fflush(stdout);
            }
            if (s_upSrcProbe && pkt.data.size() >= 8u)
            {
                static const uint8_t kCloudMarker[8] = {0x66u, 0x5du, 0x4cu, 0x4au, 0x62u, 0x56u, 0x4au, 0x49u};
                if (std::search(pkt.data.begin(), pkt.data.end(), kCloudMarker, kCloudMarker + 8u) != pkt.data.end())
                {
                    static std::atomic<uint32_t> s_arbCount{0u};
                    if (s_arbCount.fetch_add(1u, std::memory_order_relaxed) < 64u)
                    {
                        std::printf("[upsrc] arbiter pkt=0x%016llx size=%u\n",
                                    (unsigned long long)(uintptr_t)pkt.data.data(),
                                    static_cast<unsigned>(pkt.data.size()));
                        std::fflush(stdout);
                    }
                }
            }
            m_processFn(pkt.data.data(), static_cast<uint32_t>(pkt.data.size()));
        }
    }
    m_queue.clear();
}

uint8_t GifArbiter::pathPriority(GifPathId id)
{
    return static_cast<uint8_t>(id);
}
