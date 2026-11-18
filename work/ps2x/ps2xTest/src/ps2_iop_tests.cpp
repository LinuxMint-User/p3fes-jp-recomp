#include "MiniTest.h"
#include "host_services.h"
#include "ps2x/iop/ps2_path.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    class TestHost final : public ps2x::iop::IopHost
    {
    public:
        explicit TestHost(size_t bytes = 0x20000u) : guest(bytes, 0xCCu) {}

        bool readGuest(uint32_t address, void *destination, size_t size) const override
        {
            if ((size != 0u && !destination) || address > guest.size() || size > guest.size() - address)
                return false;
            if (size != 0u)
                std::memcpy(destination, guest.data() + address, size);
            return true;
        }
        bool writeGuest(uint32_t address, const void *source, size_t size) override
        {
            if ((size != 0u && !source) || address > guest.size() || size > guest.size() - address)
                return false;
            if (size != 0u)
                std::memcpy(guest.data() + address, source, size);
            return true;
        }
        bool zeroGuest(uint32_t address, size_t size) override
        {
            if (address > guest.size() || size > guest.size() - address)
                return false;
            std::fill_n(guest.begin() + address, size, uint8_t{0});
            return true;
        }
        bool normalizeGuestAddress(uint32_t address, uint32_t &normalized) const override
        {
            normalized = address;
            return address < guest.size();
        }
        uint32_t allocateIopHandle(ps2x::iop::IopHandleKind) override { return nextHandle += 0x80u; }
        uint32_t allocateGuest(uint32_t, uint32_t) override { return 0u; }
        void freeGuest(uint32_t) override {}
        void audioCommand(uint32_t, uint32_t, ps2x::iop::GuestBuffer, ps2x::iop::GuestBuffer) override
        {
            ++audioCalls;
        }
        std::string hostPath(ps2x::iop::HostPathKind) const override { return {}; }
        std::string translateGuestPath(std::string_view path) const override { return std::string(path); }
        uint64_t openHostFile(std::string_view) override { return 0u; }
        bool hostFileSize(uint64_t, uint64_t &size) const override
        {
            size = 0u;
            return false;
        }
        bool readHostFile(uint64_t, uint64_t, void *, size_t, size_t &bytesRead) override
        {
            bytesRead = 0u;
            return false;
        }
        void closeHostFile(uint64_t) override {}
        int32_t memoryCard(const ps2x::iop::MemoryCardRequest &) override { return 0; }
        bool hasGuestFunction(uint32_t) const override { return false; }
        bool invokeGuestFunction(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *) override
        {
            return false;
        }
        void log(ps2x::iop::LogLevel, std::string_view) override {}

        std::vector<uint8_t> guest;
        size_t audioCalls = 0u;
        uint32_t nextHandle = 0x1000u;
    };
}

void register_ps2_iop_tests()
{
    MiniTest::Case("PS2HostServices", [](TestCase &tc)
    {
        tc.Run("PS2 path parsing is shared and normalizes ISO/module names", [](TestCase &t)
        {
            const ps2x::iop::ParsedPs2Path cd = ps2x::iop::parsePs2Path("CDROM0:\\MODULES\\LIBSD.IRX;1");
            t.Equals(cd.device, ps2x::iop::Ps2PathDevice::Cdrom,
                     "device names should be case-insensitive");
            t.Equals(cd.path, std::string("MODULES/LIBSD.IRX"),
                     "separators and ISO version suffixes should normalize once");
            t.Equals(ps2x::iop::ps2PathLeafKey(cd), std::string("libsd"),
                     "module lookup should use a normalized IRX leaf key");

            const ps2x::iop::ParsedPs2Path rom = ps2x::iop::parsePs2Path("rom0:ROMVER");
            t.Equals(rom.device, ps2x::iop::Ps2PathDevice::Rom0,
                     "ROM0 should remain a distinct virtual device");
            t.IsFalse(static_cast<bool>(ps2x::iop::parsePs2Path("unknown0:file.irx")),
                      "unsupported devices must not fall through to cdrom0");
        });

        tc.Run("Host services activate only after a recognized module load", [](TestCase &t)
        {
            TestHost host;
            ps2x::iop::HostServices services(host);
            t.IsFalse(services.canBindRpc(0x80000701u),
                      "LIBSD RPC must not exist before LIBSD is loaded");

            const ps2x::iop::ModuleLoadResult loaded = services.loadModule("rom0:LIBSD");
            t.IsTrue(loaded.moduleId > 0, "a known module name should register an HLE load");
            t.IsTrue(services.canBindRpc(0x80000701u),
                     "loading LIBSD should activate its host RPC endpoint");

            ps2x::iop::RpcRequest request{};
            request.sid = 0x80000701u;
            request.function = 3u;
            t.IsTrue(services.handleRpc(request).handled,
                     "the activated LIBSD service should handle its RPC");
            t.Equals(host.audioCalls, 1u, "the RPC should reach the host audio contract");

            int32_t stopResult = -1;
            t.IsTrue(services.stopModule(loaded.moduleId, &stopResult),
                     "an HLE module should have a real stoppable lifecycle");
            t.Equals(stopResult, 0, "stopping an HLE module should report success");
            t.IsFalse(services.canBindRpc(0x80000701u),
                      "stopping LIBSD should deactivate its RPC endpoint");
        });

        tc.Run("unknown SID remains unhandled without a registered service", [](TestCase &t)
        {
            TestHost host;
            ps2x::iop::HostServices services(host);

            ps2x::iop::RpcRequest request{};
            request.sid = 0xDEADC0DEu;
            request.function = 0x99u;
            const ps2x::iop::RpcResult result = services.handleRpc(request);
            t.IsFalse(result.handled, "an unknown SID should not be claimed by the host services");
            t.Equals(result.resultAddress, 0u, "an unknown SID should not return a guest result address");
            t.IsFalse(result.signalNowaitCompletion, "an unknown SID should not signal nowait completion");
            t.Equals(result.callbackPolicy, ps2x::iop::CallbackPolicy::RuntimeDefault,
                     "an unknown SID should preserve runtime callback handling");
        });
    });
}
