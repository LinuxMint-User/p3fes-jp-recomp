// [EXPERIMENT] 离线 GS 光栅化基准：把 run_user.log 里某个 tick 的 [gs:draw] 列表
// 还原成 GSPrimitiveBatch，直接喂给 GSCpuBackend 计时。
// 用途：不启动游戏就能量化光栅化优化前后的每帧耗时。
//
// 用法: ps2x_gs_bench <log> <tick> [iterations] [--point]

#include "runtime/gs/gs_cpu_backend.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <chrono>
#include <string>
#include <vector>

namespace
{
    struct Line
    {
        const std::string &text;
        std::string get(const char *key) const
        {
            const std::string needle = std::string(key) + "=";
            const size_t pos = text.find(needle);
            if (pos == std::string::npos)
                return {};
            const size_t start = pos + needle.size();
            size_t end = start;
            if (start < text.size() && text[start] == '(')
            {
                end = text.find(')', start);
                return (end == std::string::npos) ? std::string{} : text.substr(start + 1, end - start - 1);
            }
            end = text.find(' ', start);
            if (end == std::string::npos)
                end = text.size();
            return text.substr(start, end - start);
        }
        double num(const char *key, double fallback = 0.0) const
        {
            const std::string v = get(key);
            return v.empty() ? fallback : std::strtod(v.c_str(), nullptr);
        }
        uint64_t hex(const char *key) const
        {
            const std::string v = get(key);
            return v.empty() ? 0ull : std::strtoull(v.c_str(), nullptr, 0);
        }
        // tbp/cbp 在日志里是不带 0x 前缀的十六进制
        uint64_t hex16(const char *key) const
        {
            const std::string v = get(key);
            return v.empty() ? 0ull : std::strtoull(v.c_str(), nullptr, 16);
        }
        void tuple3(const char *key, float &x, float &y, float &z) const
        {
            const std::string v = get(key);
            if (v.empty())
            {
                x = y = z = 0.0f;
                return;
            }
            std::sscanf(v.c_str(), "%f,%f,%f", &x, &y, &z);
        }
        void tuple2(const char *key, float &x, float &y) const
        {
            const std::string v = get(key);
            if (v.empty())
            {
                x = y = 0.0f;
                return;
            }
            std::sscanf(v.c_str(), "%f,%f", &x, &y);
        }
        void rgba(const char *key, uint8_t &r, uint8_t &g, uint8_t &b, uint8_t &a) const
        {
            const std::string v = get(key);
            unsigned rr = 0, gg = 0, bb = 0, aa = 0;
            if (!v.empty())
                std::sscanf(v.c_str(), "%u,%u,%u,%u", &rr, &gg, &bb, &aa);
            r = static_cast<uint8_t>(rr);
            g = static_cast<uint8_t>(gg);
            b = static_cast<uint8_t>(bb);
            a = static_cast<uint8_t>(aa);
        }
    };

    uint32_t g_lcg = 12345u;
    uint8_t nextByte()
    {
        g_lcg = g_lcg * 1664525u + 1013904223u;
        return static_cast<uint8_t>(g_lcg >> 24);
    }
}

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        std::printf("usage: %s <log> <tick> [iterations] [--point]\n", argv[0]);
        return 2;
    }
    const uint64_t tick = std::strtoull(argv[2], nullptr, 0);
    const int iterations = (argc >= 4) ? std::atoi(argv[3]) : 3;
    bool linear = true;
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], "--point") == 0)
            linear = false;

    std::ifstream in(argv[1]);
    if (!in)
    {
        std::printf("cannot open %s\n", argv[1]);
        return 2;
    }

    const std::string prefix = "[gs:draw] t=" + std::to_string(tick) + " ";
    std::vector<GSPrimitiveBatch> batches;
    std::string line;
    while (std::getline(in, line))
    {
        if (line.rfind(prefix, 0) != 0)
            continue;
        Line l{line};
        GSPrimitiveBatch b{};
        GSDrawState &st = b.state;
        st.prim.type = static_cast<GSPrimType>(static_cast<int>(l.num("type")));
        st.prim.tme = l.num("tme") != 0.0;
        st.prim.abe = l.num("abe") != 0.0;
        st.prim.fst = l.num("fst") != 0.0;
        st.prim.iip = l.num("iip") != 0.0;
        st.prim.ctxt = l.num("ctxt") != 0.0;
        st.context.frame.fbp = static_cast<uint32_t>(l.num("fbp"));
        st.context.frame.fbw = static_cast<uint32_t>(l.num("fbw"));
        st.context.frame.psm = static_cast<uint8_t>(l.hex("fpsm"));
        st.context.frame.fbmsk = static_cast<uint32_t>(l.hex("fbmsk"));
        st.context.zbuf.zbp = static_cast<uint32_t>(l.num("zbp"));
        st.context.zbuf.psm = static_cast<uint8_t>(l.hex("zpsm"));
        st.context.zbuf.zmask = l.hex("zmask") != 0ull;
        st.context.tex0.tbp0 = static_cast<uint32_t>(l.hex16("tbp"));
        st.context.tex0.tbw = static_cast<uint8_t>(l.num("tbw"));
        st.context.tex0.psm = static_cast<uint8_t>(l.hex("tpsm"));
        st.context.tex0.tw = static_cast<uint8_t>(l.num("tw"));
        st.context.tex0.th = static_cast<uint8_t>(l.num("th"));
        st.context.tex0.tcc = static_cast<uint8_t>(l.num("tcc"));
        st.context.tex0.tfx = static_cast<uint8_t>(l.num("tfx"));
        st.context.tex0.cbp = static_cast<uint32_t>(l.hex16("cbp"));
        st.context.tex0.cpsm = static_cast<uint8_t>(l.hex("cpsm"));
        st.context.tex0.csm = static_cast<uint8_t>(l.num("csm"));
        st.context.tex0.csa = static_cast<uint8_t>(l.num("csa"));
        st.context.tex0.cld = 1;
        st.context.clamp = l.hex("clamp");
        st.context.test = l.hex("test");
        st.context.alpha = l.hex("alpha");
        st.context.fba = l.hex("fba");
        float ofx = 0.0f, ofy = 0.0f;
        l.tuple2("xyof", ofx, ofy);
        st.context.xyoffset.ofx = static_cast<uint16_t>(ofx * 16.0f);
        st.context.xyoffset.ofy = static_cast<uint16_t>(ofy * 16.0f);
        float sx0 = 0.0f, sy0 = 0.0f, sx1 = 639.0f, sy1 = 447.0f;
        {
            const size_t pos = line.find("scissor=(");
            if (pos != std::string::npos)
                std::sscanf(line.c_str() + pos + 9, "%f,%f)-(%f,%f", &sx0, &sy0, &sx1, &sy1);
        }
        st.context.scissor.x0 = static_cast<uint16_t>(sx0);
        st.context.scissor.y0 = static_cast<uint16_t>(sy0);
        st.context.scissor.x1 = static_cast<uint16_t>(sx1);
        st.context.scissor.y1 = static_cast<uint16_t>(sy1);
        st.fogR = static_cast<uint8_t>((l.hex("fogcol") >> 0) & 0xFFu);
        st.fogG = static_cast<uint8_t>((l.hex("fogcol") >> 8) & 0xFFu);
        st.fogB = static_cast<uint8_t>((l.hex("fogcol") >> 16) & 0xFFu);
        st.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(st.context.tex0.tw, 10u));
        st.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(st.context.tex0.th, 10u));
        st.linearFilter = linear;

        b.vertexCount = (st.prim.type == GS_PRIM_SPRITE) ? 2u : 3u;
        const char *vkeys[3] = {"v0", "v1", "v2"};
        const char *skeys[3] = {"stq0", "stq1", "stq2"};
        const char *ckey[3] = {"rgba0", "rgba1", "rgba2"};
        const char *ukey[3] = {"uv0", "uv1", "uv2"};
        const float z = static_cast<float>(l.num("z0"));
        const float fog = static_cast<float>(l.num("fog0"));
        for (uint32_t i = 0; i < b.vertexCount; ++i)
        {
            GSVertex &v = b.vertices[i];
            float x = 0.0f, y = 0.0f;
            l.tuple2(vkeys[i], x, y);
            v.x = x;
            v.y = y;
            v.z = z;
            l.tuple3(skeys[i], v.s, v.t, v.q);
            float u = 0.0f, vv = 0.0f;
            l.tuple2(ukey[i], u, vv);
            v.u = 0;
            v.v = 0;
            l.rgba(ckey[i], v.r, v.g, v.b, v.a);
            v.fog = static_cast<uint8_t>(fog);
        }
        b.tick = tick;
        batches.push_back(b);
    }

    if (batches.empty())
    {
        std::printf("no [gs:draw] t=%llu lines in %s\n", static_cast<unsigned long long>(tick), argv[1]);
        return 2;
    }

    std::vector<uint8_t> vram(4u * 1024u * 1024u);
    for (size_t i = 0; i < vram.size(); ++i)
        vram[i] = nextByte();

    GSCpuBackend backend;
    backend.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
    backend.Reset();

    for (const auto &b : batches)
    {
        if (b.state.prim.tme)
            backend.LoadClut(b.state.context.tex0, b.state.texclut);
    }

    auto runOnce = [&]()
    {
        for (size_t i = 0; i < batches.size(); ++i)
        {
            backend.Submit(batches[i]);
            // 让纹理与 CLUT 跟随该图元（与运行时一致）
            if (batches[i].state.prim.tme && ((i + 1) % 8) == 0)
                backend.LoadClut(batches[i].state.context.tex0, batches[i].state.texclut);
        }
    };

    runOnce(); // warm up

    // 输出 VRAM 校验和：用于确认并行/优化前后像素结果完全一致
    {
        std::vector<uint8_t> snap;
        backend.SnapshotVram(snap);
        uint64_t hash = 1469598103934665603ull;
        for (uint8_t byte : snap)
        {
            hash ^= byte;
            hash *= 1099511628211ull;
        }
        std::printf("vram hash: %016llx size=%zu\n", static_cast<unsigned long long>(hash), snap.size());
    }

    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < iterations; ++i)
        runOnce();
    const auto end = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(end - start).count() / iterations;

    std::printf("tick=%llu prims=%zu iterations=%d mode=%s frame=%.2f ms (%.1f fps)\n",
                static_cast<unsigned long long>(tick), batches.size(), iterations,
                linear ? "linear" : "point", ms, 1000.0 / ms);
    return 0;
}
