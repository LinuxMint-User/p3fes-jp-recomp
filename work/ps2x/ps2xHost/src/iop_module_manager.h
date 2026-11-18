#pragma once

#include "ps2x/iop/iop_types.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ps2x::iop::detail
{
    // 只维护"哪些模块名已经加载"的名簿，不加载任何 IRX 内容。
    class IopModuleManager
    {
    public:
        IopModuleManager();

        void reset();
        void setServiceModuleKeys(std::vector<std::string> keys);

        [[nodiscard]] ModuleLoadResult loadHle(std::string_view path);
        // 路线 B：没有物理模块可加载，未识别的模块名也登记为已加载。
        [[nodiscard]] ModuleLoadResult loadAccepted(std::string_view path);
        [[nodiscard]] bool stopHle(int32_t moduleId, int32_t *result);

        [[nodiscard]] bool isLoaded(std::span<const std::string_view> aliases) const;
        [[nodiscard]] bool recognizes(std::string_view path) const;

    private:
        struct Record
        {
            std::string key;
            uint32_t references = 0u;
        };

        [[nodiscard]] ModuleLoadResult loadKey(std::string_view path);
        void addLoadedKey(std::string_view key);
        void removeLoadedKey(std::string_view key);

        std::unordered_set<std::string> m_builtinKeys;
        std::unordered_set<std::string> m_serviceKeys;
        std::unordered_map<int32_t, Record> m_records;
        std::unordered_map<std::string, int32_t> m_hleIdsByKey;
        std::unordered_map<std::string, uint32_t> m_loadedKeyReferences;
        int32_t m_nextHleId = 0x40000000;
    };
}
