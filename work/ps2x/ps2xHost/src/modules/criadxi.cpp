#include "module_factories.h"
#include "rpc_reply.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <map>
#include <mutex>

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
                m_callCounts.clear();
                m_next400 = kFirst400;
                m_next408 = kFirst408;
                m_next422 = kFirst422;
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
                uint32_t callIndex = 0u;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    callIndex = m_callCounts[request.function]++;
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
                if (callIndex < 4u)
                {
                    std::cerr << "[criadxi] fn=0x" << std::hex << request.function
                              << " send=0x" << request.send.size
                              << " recv=0x" << request.receive.size
                              << " reply=0x" << reply
                              << std::dec << " n=" << callIndex << std::endl;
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
            std::map<uint32_t, uint32_t> m_callCounts;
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
