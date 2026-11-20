#include "module_factories.h"
#include "rpc_reply.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <unordered_map>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kCriAdxiSid = 0x90000200u;

        // 路线 B（M0）：CRI_ADXI 的宿主替代。
        // P3FES 的 EE 侧 CRI 库只通过这个 SID 做 ADX 解码/播放控制。
        // M0 阶段不做解码，但必须返回和真驱动同形的句柄值，否则 EE 侧
        // SJX/DTX 初始化会判定"拿不到服务"。下面的数值来自真实 IRX 运行的
        // RPC 应答记录（0x2/0x400/0x408/0x422 四类句柄）。
        class CriAdxiService final : public IopService
        {
        public:
            explicit CriAdxiService(IopHost &host)
                : m_host(host)
            {
            }

            [[nodiscard]] std::string_view name() const override
            {
                return "criadxi";
            }

            [[nodiscard]] std::span<const uint32_t> sids() const override
            {
                return kSids;
            }

            void reset() override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_next400 = kFirst400;
                m_next408 = kFirst408;
                m_next422 = kFirst422;
                m_fnCalls.clear();
                m_fnWindow.clear();
                m_lastReportNs = 0;
            }

            [[nodiscard]] RpcResult handleRpc(const RpcRequest &request) override
            {
                RpcResult result;
                if (request.sid != kCriAdxiSid)
                {
                    return result;
                }

                result.handled = true;
                result.resultAddress = request.receive.address;
                result.signalCompletion = true;
                result.signalNowaitCompletion = true;

                uint32_t reply = 0u;
                bool hasReply = request.receive.size >= sizeof(uint32_t);
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    // [audio-probe] 摸清 ADX 的真实命令集：每个函数号打印前 8 次调用与参数。
                    // 现在只认识 0x2/0x400/0x408/0x422 四个句柄函数，其余全忽略；
                    // 实现播放前必须先看到"打开/播放/停止/循环/音量"到底用哪些号。
                    // [audio-probe] 每 2 秒按函数号汇总调用次数：否则"每个号只打前 8 次"
                    // 会把真正热的那条链路挡住（例如 BGM 流式喂数据）。
                    {
                        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  std::chrono::steady_clock::now().time_since_epoch())
                                                  .count();
                        if (m_lastReportNs == 0)
                        {
                            m_lastReportNs = nowNs;
                        }
                        else if (nowNs - m_lastReportNs >= 2000000000LL)
                        {
                            m_lastReportNs = nowNs;
                            std::fprintf(stderr, "[criadxi:sum]");
                            for (const auto &entry : m_fnWindow)
                            {
                                if (entry.second != 0u)
                                    std::fprintf(stderr, " %03x:%u", entry.first, entry.second);
                            }
                            std::fprintf(stderr, "\n");
                            std::fflush(stderr);
                            m_fnWindow.clear();
                        }
                        ++m_fnWindow[request.function];
                    }

                    uint32_t &calls = m_fnCalls[request.function];
                    if (calls < 12u)
                    {
                        uint32_t args[4] = {0u, 0u, 0u, 0u};
                        if (request.send.address != 0u && request.send.size != 0u)
                        {
                            const size_t bytes = request.send.size < sizeof(args) ? request.send.size : sizeof(args);
                            (void)m_host.readGuest(request.send.address, args, bytes);
                        }
                        std::fprintf(stderr,
                                     "[criadxi] fn=0x%03x n=%u send=0x%08x/%u recv=0x%08x/%u "
                                     "mode=0x%x a=[%08x %08x %08x %08x]\n",
                                     request.function, calls,
                                     request.send.address, request.send.size,
                                     request.receive.address, request.receive.size,
                                     request.mode,
                                     args[0], args[1], args[2], args[3]);
                        std::fflush(stderr);
                        // [audio-probe] 0x422 送的到底是不是 ADX 码流：dump 缓冲区前 16 字节。
                        if (request.function == 0x422u && args[1] != 0u)
                        {
                            uint8_t head[16] = {};
                            (void)m_host.readGuest(args[1], head, sizeof(head));
                            std::fprintf(stderr, "[criadxi:data] buf=0x%08x:", args[1]);
                            for (uint8_t byte : head)
                                std::fprintf(stderr, " %02x", byte);
                            std::fprintf(stderr, "\n");
                            std::fflush(stderr);
                        }
                    }
                    ++calls;
                    switch (request.function)
                    {
                    case 0x2u: // ADXI 初始化，返回服务句柄
                        reply = kInitHandle;
                        break;
                    case 0x400u: // 分配通道/工作区句柄
                        reply = m_next400;
                        m_next400 += 0x14u;
                        break;
                    case 0x408u:
                        reply = m_next408;
                        m_next408 += 0x1cu;
                        break;
                    case 0x422u:
                        reply = m_next422;
                        m_next422 += 0x30u;
                        break;
                    default:
                        break;
                    }
                }

                if (hasReply && request.receive.address != 0u)
                {
                    const std::array<uint32_t, 1> words{reply};
                    (void)writeRpcWords(m_host, request.receive, words);
                }
                return result;
            }

        private:
            inline static constexpr std::array<uint32_t, 1> kSids{kCriAdxiSid};
            static constexpr uint32_t kInitHandle = 0x00038390u;
            static constexpr uint32_t kFirst400 = 0x0003f290u;
            static constexpr uint32_t kFirst408 = 0x00038870u;
            static constexpr uint32_t kFirst422 = 0x0003e750u;

            IopHost &m_host;
            std::mutex m_mutex;
            // [audio-probe] 每个函数号被调用的次数（只用于限制打印条数）。
            std::unordered_map<uint32_t, uint32_t> m_fnCalls;
            // [audio-probe] 2 秒窗口内的调用次数（用于汇总打印）。
            std::unordered_map<uint32_t, uint32_t> m_fnWindow;
            int64_t m_lastReportNs = 0;
            uint32_t m_next400 = kFirst400;
            uint32_t m_next408 = kFirst408;
            uint32_t m_next422 = kFirst422;
        };
    }

    std::unique_ptr<IopService> createCriAdxiService(IopHost &host)
    {
        return std::make_unique<CriAdxiService>(host);
    }
}
