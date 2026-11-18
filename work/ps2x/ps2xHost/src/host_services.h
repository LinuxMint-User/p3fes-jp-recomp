#pragma once

#include "iop_module_manager.h"
#include "iop_service.h"
#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/iop_types.h"

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ps2x::iop
{
    // 路线 B（M0）：替代 IopSubsystem。只保留宿主服务与模块名簿，
    // 不再有 IOP 解释器、SIF 传输、SPU2 模型。
    class HostServices
    {
    public:
        explicit HostServices(IopHost &host);

        void reset();

        [[nodiscard]] ModuleLoadResult loadModule(std::string_view path);
        [[nodiscard]] ModuleLoadResult loadModuleBuffer(uint32_t guestAddress);
        [[nodiscard]] bool stopModule(int32_t moduleId, int32_t *result = nullptr);

        [[nodiscard]] RpcAbi selectRpcAbi(const RpcAbiRequest &request) const;
        [[nodiscard]] bool canBindRpc(uint32_t sid) const noexcept;
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request);
        void onSifTransfer(const SifTransfer &transfer);

        [[nodiscard]] DebugSnapshot debugSnapshot() const;

    private:
        [[nodiscard]] bool serviceActive(const detail::IopService &service) const;
        void rebuildRoutes();
        void recordLoadOutcome(std::string_view path, bool handled);

        IopHost &m_host;
        detail::ServiceList m_services;
        std::unordered_map<uint32_t, detail::IopService *> m_routes;
        detail::IopModuleManager m_moduleManager;
        std::vector<std::string> m_loadOutcomes;
        std::string m_lastError;
    };
}
