#include "host_services.h"

#include "module_factories.h"
#include "ps2x/iop/ps2_path.h"

#include <iostream>
#include <mutex>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace ps2x::iop
{
    HostServices::HostServices(IopHost &host)
        : m_host(host)
    {
        m_services.emplace_back(detail::createMcservService(m_host));
        m_services.emplace_back(detail::createDbcmanService(m_host));
        m_services.emplace_back(detail::createLibSdService(m_host));
        m_services.emplace_back(detail::createCriAdxiService(m_host));

        std::vector<std::string> keys;
        for (const auto &service : m_services)
        {
            for (std::string_view alias : service->moduleAliases())
            {
                keys.emplace_back(alias);
            }
        }
        m_moduleManager.setServiceModuleKeys(std::move(keys));
        rebuildRoutes();
    }

    void HostServices::reset()
    {
        m_moduleManager.reset();
        m_loadOutcomes.clear();
        for (auto &service : m_services)
        {
            if (service)
            {
                service->reset();
            }
        }
        rebuildRoutes();
    }

    bool HostServices::serviceActive(const detail::IopService &service) const
    {
        return m_moduleManager.isLoaded(service.moduleAliases());
    }

    void HostServices::rebuildRoutes()
    {
        m_routes.clear();
        m_lastError.clear();
        for (const auto &service : m_services)
        {
            if (!serviceActive(*service))
            {
                continue;
            }
            for (const uint32_t sid : service->sids())
            {
                if (!m_routes.emplace(sid, service.get()).second)
                {
                    std::ostringstream out;
                    out << "duplicate IOP SID 0x" << std::hex << sid << " in host services";
                    m_lastError = out.str();
                    m_routes.clear();
                    return;
                }
            }
        }
    }

    void HostServices::recordLoadOutcome(std::string_view path, bool handled)
    {
        constexpr size_t kMaxOutcomes = 32u;
        if (m_loadOutcomes.size() >= kMaxOutcomes)
        {
            return;
        }
        std::string message = handled ? "[host:HLE] module='" : "[host:load-failed] module='";
        message.append(path);
        message += handled ? "' served by host implementation"
                           : "' no host implementation registered";
        m_loadOutcomes.push_back(message);
        m_host.log(handled ? LogLevel::Info : LogLevel::Warning, message);
    }

    ModuleLoadResult HostServices::loadModule(std::string_view path)
    {
        const ParsedPs2Path parsed = parsePs2Path(path);
        if (!parsed)
        {
            return {true, -1, -1};
        }

        // 路线 B：不存在物理 IRX 加载。能识别为已知模块就登记到名簿，
        // 让对应的宿主服务变为可绑定；未知模块也按"加载成功"处理，
        // 与之前 PS2X_SKIP_IRX 的实测行为保持一致。
        ModuleLoadResult result = m_moduleManager.loadHle(path);
        if (result.moduleId <= 0)
        {
            result = m_moduleManager.loadAccepted(path);
        }
        rebuildRoutes();
        recordLoadOutcome(path, result.moduleId > 0);
        return result;
    }

    ModuleLoadResult HostServices::loadModuleBuffer(uint32_t guestAddress)
    {
        (void)guestAddress;
        return {true, -1, -1};
    }

    bool HostServices::stopModule(int32_t moduleId, int32_t *result)
    {
        if (!m_moduleManager.stopHle(moduleId, result))
        {
            return false;
        }
        rebuildRoutes();
        return true;
    }

    RpcAbi HostServices::selectRpcAbi(const RpcAbiRequest &request) const
    {
        for (const auto &service : m_services)
        {
            if (service && serviceActive(*service))
            {
                const RpcAbi selected = service->selectRpcAbi(request);
                if (selected != RpcAbi::RuntimeDefault)
                {
                    return selected;
                }
            }
        }
        return RpcAbi::RuntimeDefault;
    }

    bool HostServices::canBindRpc(uint32_t sid) const noexcept
    {
        return m_routes.find(sid) != m_routes.end();
    }

    RpcResult HostServices::handleRpc(const RpcRequest &request)
    {
        const auto route = m_routes.find(request.sid);
        if (route != m_routes.end())
        {
            static std::mutex s_routeMutex;
            static std::unordered_set<uint32_t> s_routeLogged;
            {
                std::lock_guard<std::mutex> lock(s_routeMutex);
                if (s_routeLogged.insert(request.sid).second)
                {
                    std::cerr << "[sif:route] sid=0x" << std::hex << request.sid
                              << " -> " << route->second->name() << std::dec << std::endl;
                }
            }
            RpcResult direct = route->second->handleRpc(request);
            if (direct.handled)
            {
                return direct;
            }
        }

        {
            static std::mutex s_unhandledMutex;
            static std::unordered_set<uint32_t> s_unhandledLogged;
            std::lock_guard<std::mutex> lock(s_unhandledMutex);
            if (s_unhandledLogged.insert(request.sid).second)
            {
                std::cerr << "[sif:route] sid=0x" << std::hex << request.sid
                          << " -> unhandled" << std::dec << std::endl;
            }
        }
        return {};
    }

    void HostServices::onSifTransfer(const SifTransfer &transfer)
    {
        for (auto &service : m_services)
        {
            if (service && serviceActive(*service))
            {
                service->onSifTransfer(transfer);
            }
        }
    }

    DebugSnapshot HostServices::debugSnapshot() const
    {
        DebugSnapshot snapshot;
        snapshot.diagnostics = m_loadOutcomes;
        if (!m_lastError.empty())
        {
            snapshot.diagnostics.push_back(m_lastError);
        }

        for (const auto &service : m_services)
        {
            DebugService row;
            row.name = service->name();
            row.sids.assign(service->sids().begin(), service->sids().end());
            row.active = serviceActive(*service);
            service->appendDebugMetrics(row.metrics);
            snapshot.services.push_back(std::move(row));
        }
        return snapshot;
    }
}
