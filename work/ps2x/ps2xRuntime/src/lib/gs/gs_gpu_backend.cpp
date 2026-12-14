#include "runtime/gs/gs_gpu_backend.h"

#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "ps2_log.h"

#include <atomic>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#if !defined(PLATFORM_VITA)
#include "raylib.h"
#include "rlgl.h"
// [PROBE] 直接读取真实 GL 状态（rlgl 有自己的缓存，出问题时不能只看它的判断）。
// [M1] rlgl.h 只在 RLGL_IMPLEMENTATION 里包含 GL 头，所以这里要自己引入：
// ES2 构建用系统 GLES2 头，否则用 raylib 自带的 GL33 glad。
#if defined(PS2X_GLES2)
#include <GLES2/gl2.h>
#else
#include "external/glad.h"
#endif
#endif

namespace
{
    // 当前生效的 GPU 后端（供主线程渲染循环调用）。同一时刻只允许一个。
    std::atomic<GSGpuBackend *> g_activeGpuBackend{nullptr};

    // [who] EE 线程花在 Submit（纹理快照/命令录制）上的时间，与 GL 线程执行命令的时间。
    // 用来判断 3D 掉帧是"提交侧"还是"绘制侧"造成的。
    std::atomic<uint64_t> g_eeSubmitNs{0u};
    std::atomic<uint64_t> g_glExecuteNs{0u};

    // 队列上限：超过就整体丢弃并重新同步，避免主线程卡顿导致内存无界增长。
    constexpr size_t kMaxQueuedCommands = 8192u;

    bool envFlag(const char *name)
    {
        const char *value = std::getenv(name);
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }

    // [EXPERIMENT] PS2X_GS_TEXFORCE_CT32=<tbp>：把该 tbp 的 **T8 图元** 强制按 CT32/tbw=4/256×256 解码上屏。
    // 验证 C-241：同一 256KB 区域"按 CT32 256×256 写、按 T8 512×512 读"是否为 32 块拼贴的根因。
    // C-243：同 tbp 上的 T4 1024×512（汉化组 logo 等）是合法独立图层，不过滤会把它一起改坏。
    // UV 分母仍用 TEX0 的 tw/th（512），因此整张 256×256 云图会铺满原图元（约 2× 放大，仅诊断用）。
    // TODO(re-eval)：诊断开关，默认关（未设置=不生效）；结论落盘后删除。
    uint32_t texForceCt32Tbp()
    {
        static const uint32_t tbp = []
        {
            const char *value = std::getenv("PS2X_GS_TEXFORCE_CT32");
            if (value == nullptr || value[0] == '\0')
                return 0xFFFFFFFFu;
            // "auto"：对所有 T8 512×512 的整屏图元生效（标题淡入层的 tbp 每帧轮换，按固定 tbp 抓不到）。
            if (std::strcmp(value, "auto") == 0)
                return 0xFFFFFFFEu;
            return static_cast<uint32_t>(std::strtoul(value, nullptr, 0));
        }();
        return tbp;
    }
}

#if !defined(PLATFORM_VITA)

namespace
{
    constexpr int kMaxTargets = 24;
    constexpr int kMaxTextures = 96;
    constexpr int kMaxFrameHeight = 512;

    // [PROBE] PS2X_GS_GPU_PRIMLOG="210,420,185-215"：逐图元打印这些 tick（支持 a-b 区间）。
    bool shouldPrimLogTick(uint64_t tick)
    {
        static const std::vector<std::pair<uint64_t, uint64_t>> ranges = []
        {
            std::vector<std::pair<uint64_t, uint64_t>> result;
            const char *value = std::getenv("PS2X_GS_GPU_PRIMLOG");
            if (value == nullptr || value[0] == '\0')
                return result;
            const std::string spec = value;
            size_t start = 0u;
            while (start < spec.size())
            {
                const size_t comma = spec.find(',', start);
                const std::string item = spec.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!item.empty())
                {
                    const size_t dash = item.find('-');
                    if (dash == std::string::npos)
                    {
                        const uint64_t v = std::strtoull(item.c_str(), nullptr, 0);
                        result.emplace_back(v, v);
                    }
                    else
                    {
                        const uint64_t a = std::strtoull(item.substr(0, dash).c_str(), nullptr, 0);
                        const uint64_t b = std::strtoull(item.substr(dash + 1).c_str(), nullptr, 0);
                        result.emplace_back(std::min(a, b), std::max(a, b));
                    }
                }
                if (comma == std::string::npos)
                    break;
                start = comma + 1u;
            }
            return result;
        }();
        static uint64_t budget = 6000u;
        if (budget == 0u || ranges.empty())
            return false;
        bool matched = false;
        for (const auto &range : ranges)
        {
            if (tick >= range.first && tick <= range.second)
            {
                matched = true;
                break;
            }
        }
        if (!matched)
            return false;
        --budget;
        return true;
    }
    // [PROBE] PS2X_GS_PRIM_BURST=<秒>：每隔 N 秒（默认 20）抓 16 个连续图元的完整状态。
    // 用于"不知道该抓哪个 tick、也不想复跑到精确时刻"的场景（例如进入 UI 后黑屏）。
    // 每批都会打印 tick，拿到后可用 PS2X_GS_GPU_PRIMLOG 精确复现。
    bool shouldPrimLogBurst()
    {
        static const int intervalSec = []
        {
            const char *value = std::getenv("PS2X_GS_PRIM_BURST");
            if (value == nullptr || value[0] == '\0')
                return 0;
            const int parsed = std::atoi(value);
            return parsed > 0 ? parsed : 20;
        }();
        if (intervalSec <= 0)
            return false;
        static std::chrono::steady_clock::time_point next =
            std::chrono::steady_clock::now() + std::chrono::seconds(intervalSec);
        static uint32_t remaining = 0u;
        const auto now = std::chrono::steady_clock::now();
        if (remaining == 0u && now >= next)
        {
            remaining = 16u;
            next = now + std::chrono::seconds(intervalSec);
        }
        if (remaining > 0u)
        {
            --remaining;
            return true;
        }
        return false;
    }
    // [PROBE] PS2X_GS_PRIM3D="<抽样间隔>[,<总条数>]"：只对画到非 0 framebuffer 的图元抽样
    // （3D 走离屏缓冲，2D HUD 走 fbp=0，用这个条件可以把两者分开）。
    // 每 N 个 3D 图元打印 1 条完整状态，默认总量 200 条。
    bool shouldPrimLog3d(uint32_t fbp)
    {
        // 第三个参数：从运行第 N 秒开始采样，避免样本被启动/读档画面提前消耗。
        static const std::array<uint32_t, 3> cfg = []
        {
            std::array<uint32_t, 3> r{0u, 200u, 0u};
            const char *value = std::getenv("PS2X_GS_PRIM3D");
            if (value != nullptr && value[0] != '\0')
            {
                const std::string spec = value;
                size_t start = 0u;
                for (size_t i = 0u; i < 3u && start <= spec.size(); ++i)
                {
                    const size_t comma = spec.find(',', start);
                    const std::string item = spec.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                    if (!item.empty())
                        r[i] = static_cast<uint32_t>(std::strtoul(item.c_str(), nullptr, 0));
                    if (comma == std::string::npos)
                        break;
                    start = comma + 1u;
                }
            }
            return r;
        }();
        if (cfg[0] == 0u || (fbp == 0u && cfg[2] == 0u))
            return false;
        static const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        if (cfg[2] > 0u && std::chrono::steady_clock::now() - start < std::chrono::seconds(cfg[2]))
            return false;
        static uint64_t seen = 0u;
        static uint64_t remaining = cfg[1];
        if (cfg[1] != 0u && remaining == 0u) // 第二个参数为 0 表示不限条数
            return false;
        ++seen;
        if ((seen % cfg[0]) != 0u)
            return false;
        if (cfg[1] != 0u)
            --remaining;
        return true;
    }
    // [PROBE] PS2X_GS_GPU_REGIONLOG="x0,y0,x1,y1[,fromTick]"：打印完整落在该矩形内的图元
    // （可选只统计 fromTick 之后），用来抓"某个界面元素为什么没画出来"，不需要事先知道 tick。
    bool shouldPrimLogRegion(uint64_t tick, float x0, float y0, float x1, float y1)
    {
        static const std::array<float, 5> region = []
        {
            std::array<float, 5> r{-1.0f, -1.0f, -1.0f, -1.0f, 0.0f};
            const char *value = std::getenv("PS2X_GS_GPU_REGIONLOG");
            if (value == nullptr || value[0] == '\0')
                return r;
            float parsed[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
            int count = 0;
            const std::string spec = value;
            size_t start = 0u;
            while (count < 5 && start <= spec.size())
            {
                const size_t comma = spec.find(',', start);
                const std::string item = spec.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!item.empty())
                    parsed[count++] = std::strtof(item.c_str(), nullptr);
                if (comma == std::string::npos)
                    break;
                start = comma + 1u;
            }
            if (count >= 4)
            {
                for (int i = 0; i < count; ++i)
                    r[static_cast<size_t>(i)] = parsed[i];
            }
            return r;
        }();
        static uint64_t budget = 100000u;
        if (region[2] < 0.0f || budget == 0u)
            return false;
        if (static_cast<double>(tick) < static_cast<double>(region[4]))
            return false;
        // 相交即可（不再要求完整落在区域内）：界面元素常被拆成很多小片，
        // 用"完整包含"会把真正的绘制图元过滤掉。
        if (x1 < region[0] || y1 < region[1] || x0 > region[2] || y0 > region[3])
            return false;
        --budget;
        return true;
    }

    // CPU 成品帧（GSCpuBackend::Present）固定按 640 像素行宽输出。
    constexpr int kPresentStride = 640;

    // 顶点格式：位置(x,y,w=q) + 颜色 + 纹理坐标(u,v) + fog。
    struct GlVertex
    {
        float x = 0.0f;
        float y = 0.0f;
        float w = 1.0f;
        float r = 0.0f;
        float g = 0.0f;
        float b = 0.0f;
        float a = 0.0f;
        float u = 0.0f;
        float v = 0.0f;
        float fog = 0.0f;
        // GL 深度：0=近、1=远，由 GS Z（0=最远，Z 越大越近）换算而来。
        float depth = 1.0f;
    };

    // 同一份 shader 源码同时面向桌面 GL 3.3 与 GLES2：
    // 通过这几个宏切换 in/out、texture/texture2D 等写法。
    // 版本在 init() 里按 rlGetVersion() 选择（raylib 的 API 在编译期已定，这里只是不写死源码）。
    const char *kShaderPreambleGl33 =
        "#version 330\n"
        "#define GS_ATTR in\n"
        "#define GS_VARY_OUT out\n"
        "#define GS_VARY_IN in\n"
        "#define GS_FRAG_DECL out vec4 fragColor;\n"
        "#define GS_FRAG fragColor\n"
        "#define GS_TEX texture\n";

    const char *kShaderPreambleEs2 =
        "#version 100\n"
        "precision highp float;\n"
        "#define GS_ATTR attribute\n"
        "#define GS_VARY_OUT varying\n"
        "#define GS_VARY_IN varying\n"
        "#define GS_FRAG_DECL\n"
        "#define GS_FRAG gl_FragColor\n"
        "#define GS_TEX texture2D\n";

    const char *kVertexBody = R"(
GS_ATTR vec3 aPosition;
GS_ATTR vec4 aColor;
GS_ATTR vec3 aTexCoord;
GS_ATTR float aDepth;
GS_VARY_OUT vec4 vColor;
GS_VARY_OUT vec2 vTexCoord;
GS_VARY_OUT float vTexQ;
GS_VARY_OUT float vFog;
uniform vec2 uViewport;
void main()
{
    // 位置不做透视除法：x/y 已是屏幕坐标。GS 的 S/T/Q 按屏幕空间线性插值，
    // 逐像素再算 S/Q，所以 q 只作为普通 varying 送下去（见片元着色器）。
    vec2 ndc = vec2(aPosition.x * uViewport.x * 2.0 - 1.0,
                    aPosition.y * uViewport.y * 2.0 - 1.0);
    float zNdc = aDepth * 2.0 - 1.0;
    gl_Position = vec4(ndc, zNdc, 1.0);
    vColor = aColor;
    vTexCoord = aTexCoord.xy;
    vTexQ = aPosition.z;
    vFog = aTexCoord.z;
}
)";

    const char *kFragmentBody = R"(
GS_VARY_IN vec4 vColor;
GS_VARY_IN vec2 vTexCoord;
GS_VARY_IN float vTexQ;
GS_VARY_IN float vFog;
GS_FRAG_DECL
uniform sampler2D uTexture;
uniform float uUseTexture;
uniform float uTexFunc;
uniform float uTextureHasAlpha;
uniform float uFogEnable;
uniform vec3 uFogColor;
uniform vec4 uAlphaTest;   // x=enable y=atst z=aref/255
uniform float uAlphaFail;  // TEST.AFAIL：0=KEEP 1=FB_ONLY 2=ZB_ONLY 3=RGB_ONLY
uniform float uForceAlpha;
uniform float uWrapMode;   // 0=repeat 1=clamp 2=region clamp
uniform vec2 uWrapMin;
uniform vec2 uWrapMax;
uniform float uCopyMode;   // 1=把目标色拷进 scratch，仅采样源纹理
uniform float uUseDst;     // 1=走 GS 语义混合
uniform sampler2D uDstTexture;
uniform vec4 uBlend;       // x=asel y=bsel z=csel w=dsel
uniform float uPabe;
uniform float uFixAlpha;   // ALPHA.FIX / 255
uniform vec2 uFbSize;
uniform vec4 uForceColor;  // a<0 表示关闭；[PROBE] PS2X_GS_GPU_TESTCOLOR 用
void main()
{
    if (uForceColor.a >= 0.0)
    {
        GS_FRAG = vec4(uForceColor.rgb, 1.0);
        return;
    }
    if (uCopyMode > 1.5)
    {
        // 2=不透明拷贝（上屏用）：GS 帧缓冲的 alpha 不是显示 alpha，
        // 原样搬到窗口会让合成器把整块画面当半透明/全透明（表现为整体很暗或全黑）。
        GS_FRAG = vec4(GS_TEX(uTexture, vTexCoord).rgb, 1.0);
        return;
    }
    if (uCopyMode > 0.5)
    {
        GS_FRAG = GS_TEX(uTexture, vTexCoord);
        return;
    }

    vec4 c = vColor;
    if (uUseTexture > 0.5)
    {
        // GS 的 S/T/Q 在屏幕空间线性插值，再逐像素除出纹理坐标。
        float q = (abs(vTexQ) > 1.0e-8) ? vTexQ : 1.0;
        vec2 uv = vTexCoord / q;
        if (uWrapMode < 0.5) uv = mod(uv, vec2(1.0));
        else if (uWrapMode < 1.5) uv = clamp(uv, vec2(0.0), vec2(1.0));
        else if (uWrapMax.x <= uWrapMin.x || uWrapMax.y <= uWrapMin.y) uv = clamp(uv, vec2(0.0), vec2(1.0));
        else uv = clamp(uv, uWrapMin, uWrapMax);

        vec4 t = GS_TEX(uTexture, uv);
        if (uTexFunc < 0.5)          // MODULATE: GS 里 >>7，即 128 视为 1.0
        {
            c = vec4(min(t.rgb * c.rgb * 2.0, vec3(1.0)),
                     (uTextureHasAlpha > 0.5) ? min(t.a * c.a * 2.0, 1.0) : c.a);
        }
        else if (uTexFunc < 1.5)     // DECAL
        {
            c = vec4(t.rgb, (uTextureHasAlpha > 0.5) ? t.a : c.a);
        }
        else                         // HIGHLIGHT / HIGHLIGHT2
        {
            c = vec4(min(t.rgb * c.rgb * 2.0 + vec3(c.a), vec3(1.0)),
                     (uTexFunc > 2.5) ? ((uTextureHasAlpha > 0.5) ? t.a : c.a)
                                      : ((uTextureHasAlpha > 0.5) ? min(t.a + c.a, 1.0) : c.a));
        }
    }
    if (uFogEnable > 0.5) c.rgb = mix(uFogColor, c.rgb, vFog);
    if (uAlphaTest.x > 0.5)
    {
        float a8 = floor(c.a * 255.0 + 0.5);
        float atst = uAlphaTest.y;
        float ref = uAlphaTest.z;
        bool pass = true;
        if (atst < 0.5) pass = false;
        else if (atst < 1.5) pass = true;
        else if (atst < 2.5) pass = (a8 < ref);
        else if (atst < 3.5) pass = (a8 <= ref);
        else if (atst < 4.5) pass = (abs(a8 - ref) < 0.5);
        else if (atst < 5.5) pass = (a8 >= ref);
        else if (atst < 6.5) pass = (a8 > ref);
        else pass = (abs(a8 - ref) >= 0.5);
        if (!pass)
        {
            // AFAIL：只有 KEEP(0) 丢弃像素；FB_ONLY(1) / RGB_ONLY(3) 仍然写颜色
            //（ZB_ONLY(2) 在绘制入口就整条跳过）。界面里常用 ATST=NEVER + AFAIL=FB_ONLY
            // 表示"无条件写"，旧实现把这类图元整条丢弃，导致未选中按钮消失。
            if (uAlphaFail < 0.5) discard;
        }
    }
    if (uUseDst > 0.5)
    {
        // GS 混合是 (A - B) * C >> 7 + D，因子单位是 128 而不是 GL 的 255。
        // 目标色由渲染线程先复制到 uDstTexture（ES2 不允许采样当前 FBO）。
        vec4 dv = GS_TEX(uDstTexture, gl_FragCoord.xy / uFbSize);
        float a8 = floor(c.a * 255.0 + 0.5);
        // PABE：源 alpha 最高位为 0 时不做混合，直接写源色。
        if (!(uPabe > 0.5 && a8 < 128.0))
        {
            float ca = (uBlend.z < 0.5) ? c.a : ((uBlend.z < 1.5) ? dv.a : uFixAlpha);
            float k = ca * (255.0 / 128.0);
            vec3 srcA = vec3((uBlend.x < 0.5) ? c.r : ((uBlend.x < 1.5) ? dv.r : 0.0),
                             (uBlend.x < 0.5) ? c.g : ((uBlend.x < 1.5) ? dv.g : 0.0),
                             (uBlend.x < 0.5) ? c.b : ((uBlend.x < 1.5) ? dv.b : 0.0));
            vec3 srcB = vec3((uBlend.y < 0.5) ? c.r : ((uBlend.y < 1.5) ? dv.r : 0.0),
                             (uBlend.y < 0.5) ? c.g : ((uBlend.y < 1.5) ? dv.g : 0.0),
                             (uBlend.y < 0.5) ? c.b : ((uBlend.y < 1.5) ? dv.b : 0.0));
            vec3 srcD = vec3((uBlend.w < 0.5) ? c.r : ((uBlend.w < 1.5) ? dv.r : 0.0),
                             (uBlend.w < 0.5) ? c.g : ((uBlend.w < 1.5) ? dv.g : 0.0),
                             (uBlend.w < 0.5) ? c.b : ((uBlend.w < 1.5) ? dv.b : 0.0));
            c.rgb = clamp((srcA - srcB) * k + srcD, 0.0, 1.0);
        }
    }
    // FBA 只在写回时把 alpha 的最高位置 1，混合与 alpha test 都用原始 alpha。
    if (uForceAlpha > 0.5)
    {
        float a8 = floor(c.a * 255.0 + 0.5);
        if (a8 < 128.0) a8 += 128.0;
        c.a = a8 / 255.0;
    }
    GS_FRAG = c;
}
)";

    // 从 VRAM 解出一块帧缓冲区域（RGBA8，行优先，y 增大方向与 GS 一致）。
    // originX/originY 是区域内第一个像素在帧缓冲里的坐标（TRXPOS/显示读取原点）。
    void decodeFrameFromVram(const uint8_t *vram,
                             uint32_t vramSize,
                             const GSFrameReg &frame,
                             int originX,
                             int originY,
                             int width,
                             int height,
                             std::vector<uint8_t> &out)
    {
        out.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, 0u);
        if (vram == nullptr || vramSize == 0u || width <= 0 || height <= 0)
            return;

        const uint32_t baseBlock = GSInternal::framePageBaseToBlock(frame.fbp);
        const uint32_t bw = (frame.fbw != 0u) ? frame.fbw : 1u;
        const bool is16 = frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S;

        for (int y = 0; y < height; ++y)
        {
            for (int x = 0; x < width; ++x)
            {
                uint8_t *dst = out.data() + (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4u;
                if (is16)
                {
                    const uint32_t offset = GSPSMCT16::addrPSMCT16(baseBlock, bw, static_cast<uint32_t>(originX + x), static_cast<uint32_t>(originY + y));
                    if (offset + 2u > vramSize)
                        continue;
                    uint16_t value = 0u;
                    std::memcpy(&value, vram + offset, sizeof(value));
                    const uint32_t r = (value >> 0u) & 0x1Fu;
                    const uint32_t g = (value >> 5u) & 0x1Fu;
                    const uint32_t b = (value >> 10u) & 0x1Fu;
                    dst[0] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
                    dst[1] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
                    dst[2] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
                    dst[3] = (value & 0x8000u) ? 0x80u : 0x00u;
                }
                else
                {
                    const uint32_t offset = GSPSMCT32::addrPSMCT32(baseBlock, bw, static_cast<uint32_t>(originX + x), static_cast<uint32_t>(originY + y));
                    if (offset + 4u > vramSize)
                        continue;
                    uint32_t value = 0u;
                    std::memcpy(&value, vram + offset, sizeof(value));
                    dst[0] = static_cast<uint8_t>(value & 0xFFu);
                    dst[1] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
                    dst[2] = static_cast<uint8_t>((value >> 16u) & 0xFFu);
                    dst[3] = (frame.psm == GS_PSM_CT24) ? 0xFFu : static_cast<uint8_t>((value >> 24u) & 0xFFu);
                }
            }
        }
    }
}

// [EXPERIMENT] 真正的 GL 光栅化器（阶段 2b）。
// 只允许在持有 GL 上下文的渲染线程（主线程）上使用。
struct GsGlRenderer
{
    struct Target
    {
        bool used = false;
        uint32_t fbp = 0u;
        uint32_t fbw = 0u;
        uint8_t psm = 0u;
        unsigned int textureId = 0u;
        unsigned int fboId = 0u;
        // 深度附件（renderbuffer）。GS 的 Z 缓冲语义靠它还原，否则 3D 没有遮挡关系。
        unsigned int depthId = 0u;
        // 混合用的目标色副本（ES2 不能采样当前 FBO）。
        unsigned int scratchTextureId = 0u;
        unsigned int scratchFboId = 0u;
        int width = 0;
        int height = 0;
        uint64_t lastUse = 0u;
        // [PROBE] 自上次 Present 以来是否有图元画进这个 target。
        bool drewSincePresent = false;
        // [PROBE] 累计画进这个 target 的图元数。
        uint64_t drawCount = 0u;
        // [PROBE] 上次上屏以来落到本 target 的图元数 / 清除次数（排查"整帧黑"）。
        uint32_t drawsSincePresent = 0u;
        uint32_t clearsSincePresent = 0u;
    };

    struct TextureEntry
    {
        bool used = false;
        uint64_t key = 0u;
        unsigned int id = 0u;
        int width = 0;
        int height = 0;
        uint64_t lastUse = 0u;
    };

    GSCpuBackend *cpu = nullptr;
    const uint8_t *vram = nullptr;
    uint32_t vramSize = 0u;
    std::vector<uint8_t> uploadScratch;

    bool initialized = false;
    bool failed = false;
    bool useVao = false;
    // [PROBE] 最近一次提交的前三个顶点。诊断打印用 CPU 副本，避免从 VBO 回读
    // （GLES2 没有 glGetBufferSubData，也不能查询 GL_VERTEX_ARRAY_BINDING）。
    GlVertex lastVertices[3] = {};
    int lastVertexCount = 0;
    bool dumpPng = false;
    bool verbose = false;

    unsigned int shaderId = 0u;
    unsigned int vaoId = 0u;
    unsigned int vboId = 0u;

    int attrPosition = -1;
    int attrColor = -1;
    int attrTexCoord = -1;
    int attrDepth = -1;
    int locViewport = -1;
    int locUseTexture = -1;
    int locTexture = -1;
    int locTexFunc = -1;
    int locTextureHasAlpha = -1;
    int locFogEnable = -1;
    int locFogColor = -1;
    int locAlphaTest = -1;
    int locAlphaFail = -1;
    int locForceAlpha = -1;
    int locWrapMode = -1;
    int locWrapMin = -1;
    int locWrapMax = -1;
    int locCopyMode = -1;
    int locUseDst = -1;
    int locDstTexture = -1;
    int locBlend = -1;
    int locPabe = -1;
    int locFixAlpha = -1;
    int locFbSize = -1;
    int locForceColor = -1;

    std::vector<Target> targets;
    std::vector<TextureEntry> textures;
    unsigned int currentTargetId = 0u;
    uint64_t clock = 0u;
    bool hasTick = false;
    uint64_t currentTick = 0u;

    uint64_t drawnPrimitives = 0u;
    uint64_t skippedUnsupported = 0u;
    uint64_t skippedTexture = 0u;
    uint64_t skippedPrimitive = 0u;
    uint64_t skippedZtest = 0u;
    uint64_t skippedDate = 0u;
    uint64_t skippedFbmsk = 0u;
    uint64_t skippedPabe = 0u;
    uint64_t skippedFramePsm = 0u;
    uint64_t skippedAlphaTest = 0u;
    uint64_t skippedBlend = 0u;
    uint64_t skippedTarget = 0u;
    uint64_t textureUploads = 0u;
    // 每执行一条 Present（= 一次翻页上屏）加一，用来量真实出帧率。
    uint64_t presents = 0u;
    uint64_t targetUploads = 0u;
    uint64_t clearCount = 0u;
    uint64_t dumpedTicks = 0u;
    // [PROBE] 收到"重帧"（图元数远超界面帧）时，临时打印前若干条图元的顶点细节。
    int primSpikeBudget = 0;
    uint64_t dumpInterval = 150u;
    uint64_t dumpLimit = 40u;
    // [PROBE] 逐帧 dump 的 tick 区间（PS2X_GS_GPU_DUMP_FROM/TO），用于抓一次性过渡帧。
    uint64_t dumpFromTick = ~0ull;
    uint64_t dumpToTick = 0ull;
    bool inDumpRange(uint64_t tick) const
    {
        return tick >= dumpFromTick && tick <= dumpToTick;
    }
    // GPU 成品帧 dump（与同一次 Present 的 CPU 成品帧对比）。
    bool dumpPresent = false;
    // PS2X_GS_GPU_DISPLAY=1：把窗口呈现的帧替换成 GPU 渲染结果（游戏逻辑仍由 CPU 驱动）。
    bool displayPresent = false;
    // 直接上屏：呈现 target 的纹理与显示区域，不读回像素。
    GsGpuPresentView presentedView{};
    bool hasPresentedView = false;
    // 上屏双缓冲（见 publishToDisplay）。
    unsigned int displayTextureIds[2] = {0u, 0u};
    unsigned int displayFboIds[2] = {0u, 0u};
    int displaySlot = 0;
    int displayTexWidth = 0;
    int displayTexHeight = 0;
    // 最近一次 publishToDisplay 产出的纹理（dump 校验用）。
    unsigned int lastPublishedTextureId = 0u;
    int lastPublishedWidth = 0;
    int lastPublishedHeight = 0;
    // 自上次 Present 以来是否有 GS 图元/clear 落到某个 target 上。
    bool frameDrawn = false;
    uint64_t presentDumpInterval = 30u;
    uint64_t presentDumpLimit = 60u;
    uint64_t presentDumps = 0u;
    int texDumpRemaining = 0;
    int texDumpWritten = 0;
    // [PROBE] 上传即 dump：每个新纹理内容只导出一次，用来判断"解码后的贴图本身"是否已经花掉。
    int texUploadDumpRemaining = 0;
    int texUploadDumpWritten = 0;
    std::vector<uint64_t> texUploadDumpKeys;
    uint64_t lastReportMs = 0u;

    bool init();
    // 按 (fbp, fbw, psm) 取/建 target。新 target 初始化成全透明黑，不再回读实时 VRAM：
    // GL 侧的既有内容必须来自按顺序回放的 UploadRegion / 绘制命令。
    Target *acquireTarget(const GSFrameReg &frame);
    Target *ensureTarget(uint32_t fbp, uint32_t fbw, uint8_t psm);
    // raylib 的 rlLoadFramebuffer / rlFramebufferAttach / rlFramebufferComplete / rlUnloadFramebuffer
    // 与 rlReadTexturePixels 内部直接调用 glBindFramebuffer，不会更新 rlgl 的 currentFbo 缓存。
    // 之后 rlEnableFramebuffer 会被缓存判成"已绑定"而跳过，所有绘制就落到了默认帧缓冲上。
    // 每次这些调用之后必须回到 0，强制让缓存与真实绑定对齐。
    void resyncFramebufferBinding();
    // 统一的无条件 FBO 绑定：不参与 rlgl 的 currentFbo 缓存。
    // 排查过程中已两次证实"缓存说已绑定、实际不是"会导致整帧画到错误目标上，
    // 而一次 glBindFramebuffer 的开销远小于一整帧丢失。
    void bindFramebuffer(unsigned int framebufferId);
    unsigned int acquireTexture(uint64_t key, const std::vector<uint8_t> &pixels,
                                int width, int height, bool linear, uint8_t psm,
                                uint32_t cbp, uint8_t cpsm, uint8_t csm, uint8_t csa);
    bool ensureScratch(Target &target);
    bool copyTargetRegion(Target &target, int x, int y, int width, int height);
    // 上屏用的双缓冲：主线程合成分辨率时必须拿到一张"不会再被写入"的纹理，
    // 否则窗口采样到正在渲染中的 target，就会出现沿对角线撕裂式闪烁。
    bool ensureDisplayTargets(int width, int height);
    bool publishToDisplay(Target &target, int x, int y, int width, int height);
    void submitVertices(const GlVertex *vertices, int count);
    void drawPrimitive(const GSPrimitiveBatch &batch, const GSGpuBackend::Command &command);
    void clearTarget(const GSContext &context, uint32_t rgba);
    void flushTick();
    void dumpTargets(uint64_t tick);
    // 把游戏线程快照好的 VRAM 区域写进同名 target。
    void uploadRegion(const GsRegionUpload &region);
    // 上屏：优先用 GL target；只有在 GL 完全没有该 target 时才用 Present 时的 VRAM 快照兜底建一张。
    void presentTarget(const GSGpuBackend::Command &command);
    bool takePresentedTexture(GsGpuPresentView &out);
    void endCommands();
};

bool GsGlRenderer::init()
{
    if (initialized)
        return true;
    if (failed)
        return false;

    dumpPng = envFlag("PS2X_GS_GPU_DUMP");
    verbose = envFlag("PS2X_GS_GPU_VERBOSE");
    // dump 很贵（glReadPixels + PNG 压缩，且必须同步等 GPU），绝不能每个 tick 都做。
    // 默认：每 150 tick（2.5 秒，且是 CPU 的 30 tick 整数倍，方便对拍）一张，最多 40 次，
    // 这样能覆盖到标题/Episode 等较晚的界面。
    if (const char *value = std::getenv("PS2X_GS_GPU_DUMP_INTERVAL"))
        dumpInterval = std::max<uint64_t>(1u, std::strtoull(value, nullptr, 0));
    if (const char *value = std::getenv("PS2X_GS_GPU_DUMP_LIMIT"))
        dumpLimit = std::strtoull(value, nullptr, 0);
    // 成品帧对拍：把每次 Present 的显示缓冲按 CPU 的裁剪方式读回。
    // PS2X_GS_PRESENT_PNG 只导出 GPU 成品帧 PNG，不启用 CPU 参考光栅化。
    dumpPresent = envFlag("PS2X_GS_GPU_PRESENT") || envFlag("PS2X_GS_PRESENT_PNG");
    displayPresent = envFlag("PS2X_GS_GPU_DISPLAY");
    if (const char *value = std::getenv("PS2X_GS_GPU_PRESENT_INTERVAL"))
        presentDumpInterval = std::max<uint64_t>(1u, std::strtoull(value, nullptr, 0));
    if (const char *value = std::getenv("PS2X_GS_GPU_PRESENT_LIMIT"))
        presentDumpLimit = std::strtoull(value, nullptr, 0);
    // 逐帧区间 dump：给一次性过渡帧用（区间内每个 tick 都导出，不受 interval 限制）。
    if (const char *value = std::getenv("PS2X_GS_GPU_DUMP_FROM"))
        dumpFromTick = std::strtoull(value, nullptr, 0);
    if (const char *value = std::getenv("PS2X_GS_GPU_DUMP_TO"))
        dumpToTick = std::strtoull(value, nullptr, 0);
    if (dumpToTick >= dumpFromTick)
    {
        dumpLimit = 100000u;
        presentDumpLimit = 100000u;
        dumpPresent = true;
    }
    // 自检：把 GL 纹理本身 dump 出来，用于区分"上传数据是黑"还是"采样/uv 错"。
    if (const char *value = std::getenv("PS2X_GS_GPU_TEXDUMP"))
        texDumpRemaining = std::atoi(value);
    if (const char *value = std::getenv("PS2X_GS_TEXDUMP"))
        texUploadDumpRemaining = std::atoi(value);

    const std::string preamble =
        (rlGetVersion() == RL_OPENGL_ES_20 || rlGetVersion() == RL_OPENGL_ES_30) ? kShaderPreambleEs2
                                                                                : kShaderPreambleGl33;
    const std::string vertexSource = preamble + kVertexBody;
    const std::string fragmentSource = preamble + kFragmentBody;
    shaderId = rlLoadShaderCode(vertexSource.c_str(), fragmentSource.c_str());
    if (shaderId == 0u)
    {
        RUNTIME_LOG("[gpu:gl] shader compile failed, GPU backend disabled" << std::endl);
        failed = true;
        return false;
    }

    attrPosition = rlGetLocationAttrib(shaderId, "aPosition");
    attrColor = rlGetLocationAttrib(shaderId, "aColor");
    attrTexCoord = rlGetLocationAttrib(shaderId, "aTexCoord");
    attrDepth = rlGetLocationAttrib(shaderId, "aDepth");
    locViewport = rlGetLocationUniform(shaderId, "uViewport");
    locUseTexture = rlGetLocationUniform(shaderId, "uUseTexture");
    locTexture = rlGetLocationUniform(shaderId, "uTexture");
    locTexFunc = rlGetLocationUniform(shaderId, "uTexFunc");
    locTextureHasAlpha = rlGetLocationUniform(shaderId, "uTextureHasAlpha");
    locFogEnable = rlGetLocationUniform(shaderId, "uFogEnable");
    locFogColor = rlGetLocationUniform(shaderId, "uFogColor");
    locAlphaTest = rlGetLocationUniform(shaderId, "uAlphaTest");
    locAlphaFail = rlGetLocationUniform(shaderId, "uAlphaFail");
    locForceAlpha = rlGetLocationUniform(shaderId, "uForceAlpha");
    locWrapMode = rlGetLocationUniform(shaderId, "uWrapMode");
    locWrapMin = rlGetLocationUniform(shaderId, "uWrapMin");
    locWrapMax = rlGetLocationUniform(shaderId, "uWrapMax");
    locCopyMode = rlGetLocationUniform(shaderId, "uCopyMode");
    locUseDst = rlGetLocationUniform(shaderId, "uUseDst");
    locDstTexture = rlGetLocationUniform(shaderId, "uDstTexture");
    locBlend = rlGetLocationUniform(shaderId, "uBlend");
    locPabe = rlGetLocationUniform(shaderId, "uPabe");
    locFixAlpha = rlGetLocationUniform(shaderId, "uFixAlpha");
    locFbSize = rlGetLocationUniform(shaderId, "uFbSize");
    locForceColor = rlGetLocationUniform(shaderId, "uForceColor");

    // 属性/uniform 位置必须是有效的，否则会出现"画了但全是黑/全错"的静默故障。
    RUNTIME_LOG("[gpu:gl] locations attr=" << attrPosition << "," << attrColor << "," << attrTexCoord
                                          << " locViewport=" << locViewport
                                          << " locTexture=" << locTexture
                                          << " locUseTexture=" << locUseTexture
                                          << " locUseDst=" << locUseDst
                                          << " locDstTexture=" << locDstTexture
                                          << std::endl);
    if (attrPosition < 0 || attrColor < 0 || attrTexCoord < 0 || attrDepth < 0 || locViewport < 0 || locTexture < 0 ||
        locUseDst < 0 || locDstTexture < 0)
    {
        RUNTIME_LOG("[gpu:gl] shader interface mismatch, GPU backend disabled" << std::endl);
        failed = true;
        return false;
    }

    vaoId = rlLoadVertexArray();
    rlEnableVertexArray(vaoId);
    useVao = (vaoId != 0u);
    vboId = rlLoadVertexBuffer(nullptr, static_cast<int>(sizeof(GlVertex) * 6u), true);

    const auto stride = static_cast<int>(sizeof(GlVertex));
    rlSetVertexAttribute(static_cast<unsigned int>(attrPosition), 3, RL_FLOAT, false, stride, 0);
    rlSetVertexAttribute(static_cast<unsigned int>(attrColor), 4, RL_FLOAT, false, stride, static_cast<int>(offsetof(GlVertex, r)));
    rlSetVertexAttribute(static_cast<unsigned int>(attrTexCoord), 3, RL_FLOAT, false, stride, static_cast<int>(offsetof(GlVertex, u)));
    rlSetVertexAttribute(static_cast<unsigned int>(attrDepth), 1, RL_FLOAT, false, stride, static_cast<int>(offsetof(GlVertex, depth)));
    rlEnableVertexAttribute(static_cast<unsigned int>(attrPosition));
    rlEnableVertexAttribute(static_cast<unsigned int>(attrColor));
    rlEnableVertexAttribute(static_cast<unsigned int>(attrTexCoord));
    rlEnableVertexAttribute(static_cast<unsigned int>(attrDepth));

    // 配置完成后必须解绑，否则 raylib 自己的绘制会沿用我们的 VAO/VBO 布局。
    rlDisableVertexArray();

    targets.resize(kMaxTargets);
    textures.resize(kMaxTextures);
    initialized = true;

    RUNTIME_LOG("[gpu:gl] initialized version=" << rlGetVersion()
                                                << " vao=" << (useVao ? 1 : 0)
                                                << " dump=" << (dumpPng ? 1 : 0)
                                                << " present=" << (dumpPresent ? 1 : 0)
                                                << " display=" << (displayPresent ? 1 : 0)
                                                << std::endl);
    return true;
}

void GsGlRenderer::resyncFramebufferBinding()
{
    bindFramebuffer(0u);
}

void GsGlRenderer::bindFramebuffer(unsigned int framebufferId)
{
    glBindFramebuffer(GL_FRAMEBUFFER, framebufferId);
    currentTargetId = framebufferId;
}

GsGlRenderer::Target *GsGlRenderer::acquireTarget(const GSFrameReg &frame)
{
    return ensureTarget(frame.fbp, frame.fbw, frame.psm);
}

GsGlRenderer::Target *GsGlRenderer::ensureTarget(uint32_t fbp, uint32_t fbw, uint8_t psm)
{
    if (fbw == 0u)
        return nullptr;

    for (auto &target : targets)
    {
        if (target.used && target.fbp == fbp && target.fbw == fbw && target.psm == psm)
        {
            target.lastUse = ++clock;
            return &target;
        }
    }

    Target *slot = nullptr;
    for (auto &target : targets)
    {
        if (!target.used)
        {
            slot = &target;
            break;
        }
    }
    if (slot == nullptr)
    {
        slot = &targets[0];
        for (auto &target : targets)
            if (target.lastUse < slot->lastUse)
                slot = &target;
        if (slot->fboId != 0u)
            rlUnloadFramebuffer(slot->fboId);
        if (slot->textureId != 0u)
        {
            // 正在上屏的纹理被回收时必须立刻失效，否则窗口会引用已删除的 GL 纹理。
            if (slot->textureId == presentedView.textureId)
            {
                presentedView = GsGpuPresentView{};
                hasPresentedView = false;
            }
            rlUnloadTexture(slot->textureId);
        }
        if (slot->scratchFboId != 0u)
            rlUnloadFramebuffer(slot->scratchFboId);
        if (slot->scratchTextureId != 0u)
            rlUnloadTexture(slot->scratchTextureId);
        slot->scratchFboId = 0u;
        slot->scratchTextureId = 0u;
        resyncFramebufferBinding();
    }

    const int width = std::min(std::max<int>(static_cast<int>(fbw) * 64, 64), 1024);
    const int height = kMaxFrameHeight;

    slot->used = true;
    slot->fbp = fbp;
    slot->fbw = fbw;
    slot->psm = psm;
    slot->width = width;
    slot->height = height;
    slot->lastUse = ++clock;
    slot->drewSincePresent = false;
    slot->drawCount = 0u;

    slot->textureId = rlLoadTexture(nullptr, width, height, RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, 1);
    if (slot->textureId == 0u)
    {
        slot->used = false;
        return nullptr;
    }
    rlTextureParameters(slot->textureId, RL_TEXTURE_MIN_FILTER, RL_TEXTURE_FILTER_NEAREST);
    rlTextureParameters(slot->textureId, RL_TEXTURE_MAG_FILTER, RL_TEXTURE_FILTER_NEAREST);
    rlTextureParameters(slot->textureId, RL_TEXTURE_WRAP_S, RL_TEXTURE_WRAP_CLAMP);
    rlTextureParameters(slot->textureId, RL_TEXTURE_WRAP_T, RL_TEXTURE_WRAP_CLAMP);

    slot->fboId = rlLoadFramebuffer();
    if (slot->fboId == 0u)
    {
        rlUnloadTexture(slot->textureId);
        slot->textureId = 0u;
        slot->used = false;
        return nullptr;
    }
    // 深度附件：PS2 的 Z 缓冲（0=最远），GL 清成 1.0 正好对应"远"。
    slot->depthId = rlLoadTextureDepth(width, height, true);
    if (slot->depthId == 0u)
    {
        rlUnloadFramebuffer(slot->fboId);
        rlUnloadTexture(slot->textureId);
        slot->fboId = 0u;
        slot->textureId = 0u;
        slot->used = false;
        return nullptr;
    }
    rlFramebufferAttach(slot->fboId, slot->textureId, RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_TEXTURE2D, 0);
    rlFramebufferAttach(slot->fboId, slot->depthId, RL_ATTACHMENT_DEPTH, RL_ATTACHMENT_RENDERBUFFER, 0);
    if (!rlFramebufferComplete(slot->fboId))
    {
        RUNTIME_LOG("[gpu:gl] framebuffer incomplete fbp=" << fbp
                                                          << " fbw=" << fbw
                                                          << " size=" << width << "x" << height << std::endl);
        rlUnloadFramebuffer(slot->fboId);
        rlUnloadTexture(slot->textureId);
        slot->fboId = 0u;
        slot->textureId = 0u;
        slot->used = false;
        return nullptr;
    }

    // 新目标内容未定义：显式清成 0，避免采样到自己没写过的区域时拿到驱动里的脏数据。
    bindFramebuffer(slot->fboId);
    rlViewport(0, 0, width, height);
    rlDisableScissorTest();
    rlColorMask(true, true, true, true);
    rlClearColor(0, 0, 0, 0);
    // 深度清屏受 glDepthMask 影响（拷贝路径会把 mask 关掉）。
    glDepthMask(GL_TRUE);
    rlClearScreenBuffers();
    bindFramebuffer(0u);
    ++targetUploads;
    return slot;
}

unsigned int GsGlRenderer::acquireTexture(uint64_t key, const std::vector<uint8_t> &pixels,
                                          int width, int height, bool linear, uint8_t psm,
                                          uint32_t cbp, uint8_t cpsm, uint8_t csm, uint8_t csa)
{
    for (auto &entry : textures)
    {
        if (entry.used && entry.key == key)
        {
            entry.lastUse = ++clock;
            return entry.id;
        }
    }

    TextureEntry *slot = nullptr;
    for (auto &entry : textures)
    {
        if (!entry.used)
        {
            slot = &entry;
            break;
        }
    }
    if (slot == nullptr)
    {
        slot = &textures[0];
        for (auto &entry : textures)
            if (entry.lastUse < slot->lastUse)
                slot = &entry;
        if (slot->id != 0u)
            rlUnloadTexture(slot->id);
    }

    const unsigned int id = rlLoadTexture(pixels.data(), width, height,
                                          RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, 1);
    if (id == 0u)
        return 0u;
    const int filter = linear ? RL_TEXTURE_FILTER_LINEAR : RL_TEXTURE_FILTER_NEAREST;
    rlTextureParameters(id, RL_TEXTURE_MIN_FILTER, filter);
    rlTextureParameters(id, RL_TEXTURE_MAG_FILTER, filter);
    rlTextureParameters(id, RL_TEXTURE_WRAP_S, RL_TEXTURE_WRAP_CLAMP);
    rlTextureParameters(id, RL_TEXTURE_WRAP_T, RL_TEXTURE_WRAP_CLAMP);
    ++textureUploads;

    // [PROBE] PS2X_GS_TEXDUMP=<N>：把新上传的**调色板**纹理导出到 /tmp，用来确认
    // "解码后的贴图"是否已经花掉（与 GL 采样无关）。只抓 T4/T8 家族（3D 场景贴图），
    // 按内容哈希去重（相同贴图每帧重传也只导一次），最多 N 张。
    const bool palettedPsm = psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH ||
                             psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    if (texUploadDumpRemaining > 0 && palettedPsm)
    {
        const size_t count = pixels.size();
        uint64_t hash = 1469598103934665603ull;
        const size_t step = std::max<size_t>(1u, count / 512u);
        for (size_t i = 0u; i < count; i += step)
        {
            hash ^= pixels[i];
            hash *= 1099511628211ull;
        }
        bool seen = false;
        for (uint64_t dumpedHash : texUploadDumpKeys)
        {
            if (dumpedHash == hash)
            {
                seen = true;
                break;
            }
        }
        if (!seen)
        {
            texUploadDumpKeys.push_back(hash);
            Image image{};
            image.data = const_cast<unsigned char *>(pixels.data());
            image.width = width;
            image.height = height;
            image.mipmaps = 1;
            image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
            const std::string path = "/tmp/ps2x_gputex_" +
                                     std::to_string(texUploadDumpWritten) + "_psm" +
                                     std::to_string(static_cast<unsigned>(psm)) + "_cbp" +
                                     std::to_string(cbp) + "_cpsm" +
                                     std::to_string(static_cast<unsigned>(cpsm)) + "_csm" +
                                     std::to_string(static_cast<unsigned>(csm)) + "_csa" +
                                     std::to_string(static_cast<unsigned>(csa)) + "_" +
                                     std::to_string(width) + "x" + std::to_string(height) + ".png";
            ExportImage(image, path.c_str());
            RUNTIME_LOG("[texdump] idx=" << texUploadDumpWritten << " psm=" << static_cast<unsigned>(psm)
                                         << " cbp=" << cbp << " cpsm=" << static_cast<unsigned>(cpsm)
                                         << " csm=" << static_cast<unsigned>(csm) << " csa=" << static_cast<unsigned>(csa)
                                         << " size=" << width << "x" << height << " path=" << path << std::endl);
            ++texUploadDumpWritten;
            --texUploadDumpRemaining;
        }
    }

    slot->used = true;
    slot->key = key;
    slot->id = id;
    slot->width = width;
    slot->height = height;
    slot->lastUse = ++clock;
    return id;
}

bool GsGlRenderer::ensureScratch(Target &target)
{
    if (target.scratchFboId != 0u)
        return true;

    target.scratchTextureId = rlLoadTexture(nullptr, target.width, target.height,
                                            RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, 1);
    if (target.scratchTextureId == 0u)
        return false;
    rlTextureParameters(target.scratchTextureId, RL_TEXTURE_MIN_FILTER, RL_TEXTURE_FILTER_NEAREST);
    rlTextureParameters(target.scratchTextureId, RL_TEXTURE_MAG_FILTER, RL_TEXTURE_FILTER_NEAREST);
    rlTextureParameters(target.scratchTextureId, RL_TEXTURE_WRAP_S, RL_TEXTURE_WRAP_CLAMP);
    rlTextureParameters(target.scratchTextureId, RL_TEXTURE_WRAP_T, RL_TEXTURE_WRAP_CLAMP);

    target.scratchFboId = rlLoadFramebuffer();
    if (target.scratchFboId == 0u)
    {
        rlUnloadTexture(target.scratchTextureId);
        target.scratchTextureId = 0u;
        return false;
    }
    rlFramebufferAttach(target.scratchFboId, target.scratchTextureId,
                        RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_TEXTURE2D, 0);
    if (!rlFramebufferComplete(target.scratchFboId))
    {
        rlUnloadFramebuffer(target.scratchFboId);
        rlUnloadTexture(target.scratchTextureId);
        target.scratchFboId = 0u;
        target.scratchTextureId = 0u;
        return false;
    }
    resyncFramebufferBinding();
    return true;
}

// 把目标 FBO 的指定区域复制到 scratch 纹理。
// 用一次全屏四边形 + 纹理采样代替 glCopyTexSubImage2D，保持 ES2 可移植。
bool GsGlRenderer::copyTargetRegion(Target &target, int x, int y, int width, int height)
{
    if (width <= 0 || height <= 0)
        return false;
    if (!ensureScratch(target))
        return false;

    bindFramebuffer(target.scratchFboId);
    currentTargetId = target.scratchFboId;
    rlViewport(x, y, width, height);
    rlDisableScissorTest();
    rlColorMask(true, true, true, true);
    rlDisableColorBlend();
    // scratch 没有深度附件：拷贝必须完全绕过 Z 测试。
    rlDisableDepthTest();
    glDepthMask(GL_FALSE);

    rlDisableShader();
    rlEnableShader(shaderId);
    const float vp[2] = {1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height)};
    rlSetUniform(locViewport, vp, RL_SHADER_UNIFORM_VEC2, 1);
    const float on = 1.0f;
    const float off = 0.0f;
    rlSetUniform(locCopyMode, &on, RL_SHADER_UNIFORM_FLOAT, 1);
    rlSetUniform(locUseTexture, &on, RL_SHADER_UNIFORM_FLOAT, 1);
    rlSetUniform(locUseDst, &off, RL_SHADER_UNIFORM_FLOAT, 1);
    rlSetUniform(locPabe, &off, RL_SHADER_UNIFORM_FLOAT, 1);
    const int samplerUnit = 0;
    rlSetUniform(locTexture, &samplerUnit, RL_SHADER_UNIFORM_SAMPLER2D, 1);
    // 强制重新绑定：rlLoadTexture/rlUpdateTexture/rlReadTexturePixels 内部直接 glBindTexture，
    // 不会更新 rlgl 的 activeTextureId 缓存；缓存一旦与实际绑定不一致，rlEnableTexture
    // 会跳过绑定，shader 就采到了上一张纹理（表现为整帧黑）。
    rlActiveTextureSlot(0);
    rlDisableTexture();
    rlEnableTexture(target.textureId);

    const float fw = static_cast<float>(target.width);
    const float fh = static_cast<float>(target.height);
    const float w = static_cast<float>(width);
    const float h = static_cast<float>(height);
    const float u0 = static_cast<float>(x) / fw;
    const float v0 = static_cast<float>(y) / fh;
    const float u1 = static_cast<float>(x + width) / fw;
    const float v1 = static_cast<float>(y + height) / fh;

    GlVertex quad[6];
    auto setCorner = [](GlVertex &vertex, float px, float py, float u, float v)
    {
        vertex = GlVertex{};
        vertex.x = px;
        vertex.y = py;
        vertex.w = 1.0f;
        vertex.r = 1.0f;
        vertex.g = 1.0f;
        vertex.b = 1.0f;
        vertex.a = 1.0f;
        vertex.u = u;
        vertex.v = v;
    };
    setCorner(quad[0], 0.0f, 0.0f, u0, v0);
    setCorner(quad[1], w, 0.0f, u1, v0);
    setCorner(quad[2], w, h, u1, v1);
    setCorner(quad[3], 0.0f, 0.0f, u0, v0);
    setCorner(quad[4], w, h, u1, v1);
    setCorner(quad[5], 0.0f, h, u0, v1);
    submitVertices(quad, 6);
    return true;
}

bool GsGlRenderer::ensureDisplayTargets(int width, int height)
{
    if (width <= 0 || height <= 0)
        return false;
    if (displayTextureIds[0] != 0u && displayTexWidth == width && displayTexHeight == height)
        return true;
    for (int i = 0; i < 2; ++i)
    {
        if (displayFboIds[i] != 0u)
        {
            rlUnloadFramebuffer(displayFboIds[i]);
            displayFboIds[i] = 0u;
        }
        if (displayTextureIds[i] != 0u)
        {
            rlUnloadTexture(displayTextureIds[i]);
            displayTextureIds[i] = 0u;
        }
        displayTextureIds[i] = rlLoadTexture(nullptr, width, height,
                                             RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, 1);
        if (displayTextureIds[i] == 0u)
            return false;
        rlTextureParameters(displayTextureIds[i], RL_TEXTURE_MIN_FILTER, RL_TEXTURE_FILTER_NEAREST);
        rlTextureParameters(displayTextureIds[i], RL_TEXTURE_MAG_FILTER, RL_TEXTURE_FILTER_NEAREST);
        rlTextureParameters(displayTextureIds[i], RL_TEXTURE_WRAP_S, RL_TEXTURE_WRAP_CLAMP);
        rlTextureParameters(displayTextureIds[i], RL_TEXTURE_WRAP_T, RL_TEXTURE_WRAP_CLAMP);
        displayFboIds[i] = rlLoadFramebuffer();
        if (displayFboIds[i] == 0u)
            return false;
        rlFramebufferAttach(displayFboIds[i], displayTextureIds[i],
                            RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_TEXTURE2D, 0);
        if (!rlFramebufferComplete(displayFboIds[i]))
            return false;
    }
    resyncFramebufferBinding();
    displayTexWidth = width;
    displayTexHeight = height;
    displaySlot = 0;
    return true;
}

// 把 target 的显示区域拷进一张独立的显示纹理，并把它交给主线程。
// 双缓冲 + 每次 Present 换一张，保证窗口读到的纹理不会再被渲染写入。
bool GsGlRenderer::publishToDisplay(Target &target, int x, int y, int width, int height)
{
    if (!ensureDisplayTargets(width, height))
        return false;

    // [PROBE] 前几次上屏直接读回源/目标的中心像素：一次性区分
    // "target 就是黑"和"拷贝管线坏了"（两者症状都是窗口黑屏）。
    static int s_publishProbe = 0;
    const bool probe = (s_publishProbe < 6);
    if (probe)
    {
        bindFramebuffer(target.fboId);
        unsigned char srcPixel[4] = {0u, 0u, 0u, 0u};
        glReadPixels(x + width / 2, y + height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, srcPixel);
        std::printf("[gpu:publish] n=%d src=fbp%u/%dx%d region=%d,%d %dx%d center=%u,%u,%u,%u\n",
                    s_publishProbe, (unsigned)target.fbp, target.width, target.height,
                    x, y, width, height,
                    (unsigned)srcPixel[0], (unsigned)srcPixel[1],
                    (unsigned)srcPixel[2], (unsigned)srcPixel[3]);
        std::fflush(stdout);
    }

    const int slot = displaySlot;
    bindFramebuffer(displayFboIds[slot]);
    rlViewport(0, 0, width, height);
    rlDisableScissorTest();
    rlColorMask(true, true, true, true);
    rlDisableColorBlend();
    // 显示 FBO 没有深度附件：上屏拷贝必须绕过 Z 测试。
    rlDisableDepthTest();
    glDepthMask(GL_FALSE);

    rlDisableShader();
    rlEnableShader(shaderId);
    const float vp[2] = {1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height)};
    rlSetUniform(locViewport, vp, RL_SHADER_UNIFORM_VEC2, 1);
    const float opaqueCopy = 2.0f; // 见 fragment shader：1=保留 alpha，2=alpha 强制 1
    const float on = 1.0f;
    const float off = 0.0f;
    rlSetUniform(locCopyMode, &opaqueCopy, RL_SHADER_UNIFORM_FLOAT, 1);
    rlSetUniform(locUseTexture, &on, RL_SHADER_UNIFORM_FLOAT, 1);
    rlSetUniform(locUseDst, &off, RL_SHADER_UNIFORM_FLOAT, 1);
    rlSetUniform(locPabe, &off, RL_SHADER_UNIFORM_FLOAT, 1);
    const float noForce[4] = {0.0f, 0.0f, 0.0f, -1.0f};
    rlSetUniform(locForceColor, noForce, RL_SHADER_UNIFORM_VEC4, 1);
    const int samplerUnit = 0;
    rlSetUniform(locTexture, &samplerUnit, RL_SHADER_UNIFORM_SAMPLER2D, 1);
    // 强制重新绑定：rlLoadTexture/rlUpdateTexture/rlReadTexturePixels 内部直接 glBindTexture，
    // 不会更新 rlgl 的 activeTextureId 缓存；缓存一旦与实际绑定不一致，rlEnableTexture
    // 会跳过绑定，shader 就采到了上一张纹理（表现为整帧黑）。
    rlActiveTextureSlot(0);
    rlDisableTexture();
    rlEnableTexture(target.textureId);

    const float fw = static_cast<float>(target.width);
    const float fh = static_cast<float>(target.height);
    const float w = static_cast<float>(width);
    const float h = static_cast<float>(height);
    const float u0 = static_cast<float>(x) / fw;
    const float v0 = static_cast<float>(y) / fh;
    const float u1 = static_cast<float>(x + width) / fw;
    const float v1 = static_cast<float>(y + height) / fh;
    GlVertex quad[6];
    auto setCorner = [](GlVertex &vertex, float px, float py, float u, float v)
    {
        vertex = GlVertex{};
        vertex.x = px;
        vertex.y = py;
        vertex.w = 1.0f;
        vertex.r = 1.0f;
        vertex.g = 1.0f;
        vertex.b = 1.0f;
        vertex.a = 1.0f;
        vertex.u = u;
        vertex.v = v;
    };
    setCorner(quad[0], 0.0f, 0.0f, u0, v0);
    setCorner(quad[1], w, 0.0f, u1, v0);
    setCorner(quad[2], w, h, u1, v1);
    setCorner(quad[3], 0.0f, 0.0f, u0, v0);
    setCorner(quad[4], w, h, u1, v1);
    setCorner(quad[5], 0.0f, h, u0, v1);
    submitVertices(quad, 6);

    if (probe)
    {
        unsigned char dstPixel[4] = {0u, 0u, 0u, 0u};
        glReadPixels(width / 2, height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, dstPixel);
        std::printf("[gpu:publish] n=%d dstTex=%u center=%u,%u,%u,%u\n",
                    s_publishProbe, displayTextureIds[slot],
                    (unsigned)dstPixel[0], (unsigned)dstPixel[1],
                    (unsigned)dstPixel[2], (unsigned)dstPixel[3]);
        std::fflush(stdout);
        ++s_publishProbe;
    }

    presentedView.textureId = displayTextureIds[slot];
    presentedView.textureWidth = width;
    presentedView.textureHeight = height;
    presentedView.x = 0;
    presentedView.y = 0;
    presentedView.width = width;
    presentedView.height = height;
    hasPresentedView = true;
    lastPublishedTextureId = displayTextureIds[slot];
    lastPublishedWidth = width;
    lastPublishedHeight = height;
    displaySlot ^= 1;

    bindFramebuffer(0u);
    return true;
}

void GsGlRenderer::submitVertices(const GlVertex *vertices, int count)
{
    const auto stride = static_cast<int>(sizeof(GlVertex));
    rlUpdateVertexBuffer(vboId, vertices, count * static_cast<int>(sizeof(GlVertex)), 0);
    // [PROBE] 留一份 CPU 副本给诊断打印，不需要再从 VBO 回读（GLES2 无此能力）。
    lastVertexCount = std::min(count, 3);
    std::memcpy(lastVertices, vertices, sizeof(GlVertex) * static_cast<size_t>(lastVertexCount));
    // 必须成对使用 rlgl 的 VAO 接口：它维护自己的绑定缓存，
    // 裸 glBindVertexArray 会让缓存与真实状态失配（后续 raylib 绘制会画错目标）。
    // ES2 下 VAO 是 OES 扩展，rlEnableVertexArray 内部已做了可用性判断。
    if (useVao)
        rlEnableVertexArray(static_cast<unsigned int>(vaoId));
    rlSetVertexAttribute(static_cast<unsigned int>(attrPosition), 3, RL_FLOAT, false, stride, 0);
    rlSetVertexAttribute(static_cast<unsigned int>(attrColor), 4, RL_FLOAT, false, stride, static_cast<int>(offsetof(GlVertex, r)));
    rlSetVertexAttribute(static_cast<unsigned int>(attrTexCoord), 3, RL_FLOAT, false, stride, static_cast<int>(offsetof(GlVertex, u)));
    if (attrDepth >= 0)
    {
        rlSetVertexAttribute(static_cast<unsigned int>(attrDepth), 1, RL_FLOAT, false, stride, static_cast<int>(offsetof(GlVertex, depth)));
        rlEnableVertexAttribute(static_cast<unsigned int>(attrDepth));
    }
    rlEnableVertexAttribute(static_cast<unsigned int>(attrPosition));
    rlEnableVertexAttribute(static_cast<unsigned int>(attrColor));
    rlEnableVertexAttribute(static_cast<unsigned int>(attrTexCoord));
    rlDrawVertexArray(0, count);
    // 必须用 raylib 的接口收尾：rlgl 维护 VAO 绑定缓存，
    // 裸解绑会让缓存与真实状态失配，后续 raylib 绘制会沿用我们的 VAO（整窗黑屏）。
    rlEnableVertexArray(0);
}

void GsGlRenderer::drawPrimitive(const GSPrimitiveBatch &batch, const GSGpuBackend::Command &command)
{
    const GSDrawState &state = batch.state;
    const GSContext &ctx = state.context;

    const bool isSprite = state.prim.type == GS_PRIM_SPRITE;
    const bool isTriangle = state.prim.type == GS_PRIM_TRIANGLE ||
                            state.prim.type == GS_PRIM_TRISTRIP ||
                            state.prim.type == GS_PRIM_TRIFAN;
    if (!isSprite && !isTriangle)
    {
        ++skippedPrimitive;
        return;
    }
    if (isSprite ? (batch.vertexCount < 2u) : (batch.vertexCount < 3u))
    {
        ++skippedPrimitive;
        return;
    }

    // 没有深度附件：ZALWAYS 直接画；ZGEQUAL/ZGREATER 无法测试，但比丢弃更接近结果
    // （2D UI 的 z 通常恒定，等价于总是通过）。ZNEVER 与 CPU 一样整块丢弃。
    const uint32_t ztest = static_cast<uint32_t>((ctx.test >> 17u) & 3u);
    if (ztest == 0u)
    {
        ++skippedZtest;
        return;
    }
    if (((ctx.test >> 14u) & 1u) != 0u)
    {
        ++skippedDate;
        return;
    }
    if (ctx.frame.psm != GS_PSM_CT32 && ctx.frame.psm != GS_PSM_CT24 &&
        ctx.frame.psm != GS_PSM_CT16 && ctx.frame.psm != GS_PSM_CT16S)
    {
        ++skippedFramePsm;
        return;
    }

    // alpha 测试的 afail：KEEP(0) 丢弃像素、FB_ONLY(1)/RGB_ONLY(3) 仍写颜色、
    // ZB_ONLY(2) 只写深度（本后端没有可用的深度输出，整条跳过）。
    const bool alphaTest = (ctx.test & 0x1u) != 0u;
    const uint32_t afail = static_cast<uint32_t>((ctx.test >> 12u) & 3u);
    if (alphaTest && afail == 2u)
    {
        ++skippedAlphaTest;
        return;
    }

    // GS 语义混合：(A - B) * C >> 7 + D。所有 ALPHA 组合都能在 shader 里表达，
    // 目标色由渲染线程先复制到 scratch 纹理，因此不再需要固定功能混合。
    // [EXPERIMENT] PS2X_GS_GPU_NOBLEND=1：强制关闭混合，用来区分"没画"和"混合算成黑的"。
    static const bool s_forceNoBlend = envFlag("PS2X_GS_GPU_NOBLEND");
    const bool blendEnable = state.prim.abe && !s_forceNoBlend;
    const uint64_t alphaReg = ctx.alpha;
    const uint32_t asel = static_cast<uint32_t>(alphaReg & 3u);
    const uint32_t bsel = static_cast<uint32_t>((alphaReg >> 2u) & 3u);
    const uint32_t csel = static_cast<uint32_t>((alphaReg >> 4u) & 0x3u);
    const uint32_t dsel = static_cast<uint32_t>((alphaReg >> 6u) & 3u);
    const float blendFix = static_cast<float>((alphaReg >> 32u) & 0xFFu) / 255.0f;

    Target *target = acquireTarget(ctx.frame);
    if (target == nullptr)
    {
        ++skippedTarget;
        return;
    }
    if (ctx.scissor.x1 < ctx.scissor.x0 || ctx.scissor.y1 < ctx.scissor.y0)
        return;

    const int framebufferWidth = target->width;
    const int framebufferHeight = target->height;

    unsigned int textureId = rlGetTextureIdDefault();
    int decodedW = 0;
    int decodedH = 0;
    float useTexture = 0.0f;
    float wrapMode = 0.0f;
    float wrapMinU = 0.0f;
    float wrapMinV = 0.0f;
    float wrapMaxU = 1.0f;
    float wrapMaxV = 1.0f;
    if (state.prim.tme)
    {
        if (!command.hasTexture || !command.texturePixels ||
            command.texturePixels->empty())
        {
            ++skippedTexture;
            return;
        }
        textureId = acquireTexture(command.textureKey, *command.texturePixels,
                                   static_cast<int>(command.textureWidth),
                                   static_cast<int>(command.textureHeight),
                                   command.textureLinear, command.texturePsm,
                                   command.textureCbp, command.textureCpsm,
                                   command.textureCsm, command.textureCsa);
        decodedW = static_cast<int>(command.textureWidth);
        decodedH = static_cast<int>(command.textureHeight);
        if (textureId == 0u)
        {
            ++skippedTexture;
            return;
        }
        useTexture = 1.0f;

        // [PROBE] PS2X_GS_3DTEXDUMP=<N>：导出 3D（非 sprite）draw 实际使用的解码纹理，
        // 按 tbp/cbp/tw/th/psm 去重，绕过 texdump 的内容哈希去重，
        // 便于把图元日志里的 tbp/cbp 与真实上传像素一一对应。
        static const int s_3dTexDumpLimit = []()
        {
            const char *value = std::getenv("PS2X_GS_3DTEXDUMP");
            return (value != nullptr) ? std::atoi(value) : 0;
        }();
        static const uint64_t s_3dTexDumpFrom = []()
        {
            const char *value = std::getenv("PS2X_GS_3DTEXDUMP_FROM");
            return (value != nullptr) ? std::strtoull(value, nullptr, 0) : 0ull;
        }();
        // 只导出指定 tbp 的贴图（逗号分隔，如 "0x2bc0,0x3100"），避免被过场/菜单的贴图占满名额。
        static const std::vector<uint32_t> s_3dTexDumpTbps = []()
        {
            std::vector<uint32_t> out;
            const char *value = std::getenv("PS2X_GS_3DTEXDUMP_TBP");
            if (value == nullptr || value[0] == '\0')
                return out;
            const std::string spec = value;
            size_t start = 0u;
            while (start < spec.size())
            {
                const size_t comma = spec.find(',', start);
                const std::string item = spec.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!item.empty())
                    out.push_back(static_cast<uint32_t>(std::strtoul(item.c_str(), nullptr, 0)));
                if (comma == std::string::npos)
                    break;
                start = comma + 1u;
            }
            return out;
        }();
        static std::vector<uint64_t> s_3dTexDumpKeys;
        const bool tbpWanted = s_3dTexDumpTbps.empty() ||
                               std::find(s_3dTexDumpTbps.begin(), s_3dTexDumpTbps.end(), ctx.tex0.tbp0) != s_3dTexDumpTbps.end();
        if (s_3dTexDumpLimit > 0 && tbpWanted && batch.tick >= s_3dTexDumpFrom && !isSprite &&
            command.texturePixels != nullptr && !command.texturePixels->empty())
        {
            // 用 GL 纹理键去重：同一 tbp 的贴图内容被重新解码/上传时会再次导出，
            // 避免像按 tbp/cbp/尺寸去重那样只看到旧内容。
            const uint64_t dumpKey = command.textureKey;
            if (std::find(s_3dTexDumpKeys.begin(), s_3dTexDumpKeys.end(), dumpKey) == s_3dTexDumpKeys.end() &&
                s_3dTexDumpKeys.size() < static_cast<size_t>(s_3dTexDumpLimit))
            {
                s_3dTexDumpKeys.push_back(dumpKey);
                Image image{};
                image.data = const_cast<unsigned char *>(command.texturePixels->data());
                image.width = decodedW;
                image.height = decodedH;
                image.mipmaps = 1;
                image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                const std::string path = "/tmp/ps2x_3dtex_" +
                                         std::to_string(s_3dTexDumpKeys.size() - 1u) +
                                         "_tick" + std::to_string(batch.tick) +
                                         "_tbp" + std::to_string(static_cast<unsigned>(ctx.tex0.tbp0)) +
                                         "_cbp" + std::to_string(static_cast<unsigned>(ctx.tex0.cbp)) +
                                         "_" + std::to_string(decodedW) + "x" + std::to_string(decodedH) + ".png";
                ExportImage(image, path.c_str());
            }
        }

        const uint64_t clampReg = ctx.clamp;
        const uint32_t wrapU = static_cast<uint32_t>(clampReg & 3u);
        const uint32_t wrapV = static_cast<uint32_t>((clampReg >> 2u) & 3u);
        if (wrapU == 0u && wrapV == 0u)
        {
            wrapMode = 0.0f;
        }
        else if (wrapU <= 1u && wrapV <= 1u)
        {
            wrapMode = 1.0f;
        }
        else
        {
            // REGION_REPEAT 无法用 ES2 表达，退化成 REGION_CLAMP 并记录。
            if (wrapU == 3u || wrapV == 3u)
                ++skippedUnsupported;
            wrapMode = 2.0f;
            const float tw = static_cast<float>(std::max<uint16_t>(state.textureWidth, 1u));
            const float th = static_cast<float>(std::max<uint16_t>(state.textureHeight, 1u));
            wrapMinU = static_cast<float>((clampReg >> 4u) & 0x3FFu) / tw;
            wrapMaxU = static_cast<float>((clampReg >> 14u) & 0x3FFu) / tw;
            wrapMinV = static_cast<float>((clampReg >> 24u) & 0x3FFu) / th;
            wrapMaxV = static_cast<float>((clampReg >> 34u) & 0x3FFu) / th;
        }
    }

    const float invWidth = 1.0f / static_cast<float>(framebufferWidth);
    const float invHeight = 1.0f / static_cast<float>(framebufferHeight);
    const float texWidth = static_cast<float>(std::max<uint16_t>(state.textureWidth, 1u));
    const float texHeight = static_cast<float>(std::max<uint16_t>(state.textureHeight, 1u));

    auto texCoordFor = [&](const GSVertex &vertex, float &u, float &v)
    {
        if (state.prim.fst)
        {
            u = static_cast<float>(vertex.u >> 4) / texWidth;
            v = static_cast<float>(vertex.v >> 4) / texHeight;
        }
        else
        {
            // STQ：S/T 原样送下去，由片元着色器按插值后的 Q 逐像素做除法
            //（与 CPU 光栅化一致；逐顶点预除会在 Q 变化时退化成仿射贴图）。
            u = vertex.s;
            v = vertex.t;
        }
    };

    GlVertex vertices[6];
    int vertexCount = 0;
    const float ofx = static_cast<float>(ctx.xyoffset.ofx >> 4);
    const float ofy = static_cast<float>(ctx.xyoffset.ofy >> 4);

    // [PROBE] PS2X_GS_GPU_PRIMLOG=210,420：逐图元打印指定 tick 的绘制参数。
    // 用来离线判断"为什么这一帧的 GL 结果是黑的"。
    const bool primLog = shouldPrimLogTick(batch.tick);

    if (isSprite)
    {
        const GSVertex v0 = batch.vertices[0];
        const GSVertex v1 = batch.vertices[1];
        // 精灵的 Z 取第二个顶点（与 CPU 光栅化一致）；GS Z 越大越近，GL 深度越大越远。
        const double spriteZ = std::min(std::max(static_cast<double>(v1.z), 0.0), 16777215.0);
        const float spriteDepth = static_cast<float>(1.0 - spriteZ / 16777215.0);
        // CPU 精灵路径先把坐标截断成整数再对齐 xyoffset，这里保持一致。
        const int ofxInt = ctx.xyoffset.ofx >> 4;
        const int ofyInt = ctx.xyoffset.ofy >> 4;
        const int ix0 = static_cast<int>(v0.x) - ofxInt;
        const int iy0 = static_cast<int>(v0.y) - ofyInt;
        const int ix1 = static_cast<int>(v1.x) - ofxInt;
        const int iy1 = static_cast<int>(v1.y) - ofyInt;
        const int minX = std::min(ix0, ix1);
        const int minY = std::min(iy0, iy1);
        const float x0 = static_cast<float>(minX);
        const float y0 = static_cast<float>(minY);
        const float spanX = static_cast<float>(std::max(1, std::abs(ix1 - ix0)));
        const float spanY = static_cast<float>(std::max(1, std::abs(iy1 - iy0)));
        const float x1 = x0 + spanX;
        const float y1 = y0 + spanY;

        // 精灵的颜色/fog 取 v1，和 CPU 精灵路径一致。
        const float r = static_cast<float>(v1.r) / 255.0f;
        const float g = static_cast<float>(v1.g) / 255.0f;
        const float b = static_cast<float>(v1.b) / 255.0f;
        const float a = static_cast<float>(v1.a) / 255.0f;
        const float fog = static_cast<float>(v1.fog) / 255.0f;

        // CPU 精灵路径先做 s/q 再线性插值，所以这里也直接给除好的 uv（w=1）。
        float u0 = 0.0f, vv0 = 0.0f, u1 = 0.0f, vv1 = 0.0f;
        if (useTexture > 0.5f)
        {
            auto spriteUv = [&](const GSVertex &vertex, float &u, float &vv)
            {
                if (state.prim.fst)
                {
                    u = static_cast<float>(vertex.u >> 4) / texWidth;
                    vv = static_cast<float>(vertex.v >> 4) / texHeight;
                }
                else
                {
                    const float q = (std::fabs(vertex.q) > 1.0e-8f) ? std::fabs(vertex.q) : 1.0f;
                    u = vertex.s / q;
                    vv = vertex.t / q;
                }
            };
            spriteUv(v0, u0, vv0);
            spriteUv(v1, u1, vv1);
        }

        GlVertex corners[4];
        for (auto &corner : corners)
        {
            corner.w = 1.0f;
            corner.r = r;
            corner.g = g;
            corner.b = b;
            corner.a = a;
            corner.fog = fog;
            corner.depth = spriteDepth;
        }
        corners[0].x = x0; corners[0].y = y0; // 左上
        corners[0].u = u0; corners[0].v = vv0;
        corners[1].x = x0; corners[1].y = y1; // 左下
        corners[1].u = u0; corners[1].v = vv1;
        corners[2].x = x1; corners[2].y = y1; // 右下
        corners[2].u = u1; corners[2].v = vv1;
        corners[3].x = x1; corners[3].y = y0; // 右上
        corners[3].u = u1; corners[3].v = vv0;

        vertices[0] = corners[0];
        vertices[1] = corners[1];
        vertices[2] = corners[2];
        vertices[3] = corners[0];
        vertices[4] = corners[2];
        vertices[5] = corners[3];
        vertexCount = 6;
    }
    else
    {
        const bool iip = state.prim.iip;
        const GSVertex flat = batch.vertices[2];
        for (unsigned int i = 0; i < 3u; ++i)
        {
            const GSVertex &source = iip ? batch.vertices[i] : flat;
            const GSVertex &position = batch.vertices[i];
            GlVertex &out = vertices[vertexCount++];
            out.x = position.x - ofx;
            out.y = position.y - ofy;
            out.r = static_cast<float>(source.r) / 255.0f;
            out.g = static_cast<float>(source.g) / 255.0f;
            out.b = static_cast<float>(source.b) / 255.0f;
            out.a = static_cast<float>(source.a) / 255.0f;
            out.fog = static_cast<float>(source.fog) / 255.0f;
            out.w = 1.0f;
            // GS Z：0=最远、越大越近；换算成 GL 深度（0=近、1=远）。
            const double zClamped = std::min(std::max(position.z, 0.0), 16777215.0);
            out.depth = static_cast<float>(1.0 - zClamped / 16777215.0);
            out.u = 0.0f;
            out.v = 0.0f;
            if (useTexture > 0.5f)
            {
                texCoordFor(position, out.u, out.v);
                // STQ 的 Q 交给片元着色器；FST 已是归一化纹理坐标，q 保持 1。
                if (!state.prim.fst)
                    out.w = position.q;
            }
        }
    }

    float bboxMinX = 1.0e9f, bboxMinY = 1.0e9f, bboxMaxX = -1.0e9f, bboxMaxY = -1.0e9f;
    for (int i = 0; i < vertexCount; ++i)
    {
        bboxMinX = std::min(bboxMinX, vertices[i].x);
        bboxMinY = std::min(bboxMinY, vertices[i].y);
        bboxMaxX = std::max(bboxMaxX, vertices[i].x);
        bboxMaxY = std::max(bboxMaxY, vertices[i].y);
    }

    // [PROBE] TODO(remove) C-233：PS2X_GS_PRIMSUM=<起始帧f> 时，取第一个 f>=起始帧 的整帧，
    // 把该帧全部图元按 (fbp,tbp,psm,tw,th,tme,abe,atst,sprite) 聚合，帧结束时按覆盖面积降序打印。
    // 目的：找出真正覆盖屏幕且 alpha≠0 的那批图元（此前每帧只打第一条，那条 a=0 会被 alpha test 丢弃）。
    // 只打印一次，随后自动停用。
    static const uint64_t s_primSumStart = []
    {
        const char *v = std::getenv("PS2X_GS_PRIMSUM");
        return (v != nullptr && v[0] != '\0') ? std::strtoull(v, nullptr, 0) : ~0ull;
    }();
    struct PrimSumAgg
    {
        uint32_t fbp, tbp, psm, tw, th;
        int tme, abe, atst, sprite;
        uint64_t count;
        double areaSum, maxArea;
        unsigned amin, amax;
    };
    static std::vector<PrimSumAgg> s_primSumAggs;
    static uint64_t s_primSumFrame = ~0ull;
    static uint64_t s_primSumLastFrame = ~0ull;
    static uint64_t s_primSumFloor = 0ull;
    static int s_primSumDumped = 0;
    // 最多抓 3 个“含全屏纹理网”的帧（纹理组覆盖面积 ≥ 半屏），彼此至少隔 30 帧，
    // 跳过 OP/转场等没有全屏纹理层的帧。
    constexpr int kPrimSumMaxDump = 3;
    if (s_primSumStart != ~0ull && s_primSumDumped < kPrimSumMaxDump)
    {
        const uint64_t curFrame = GSCpuBackend::PresentCount();
        if (s_primSumFrame == ~0ull && curFrame >= s_primSumStart && curFrame >= s_primSumFloor)
            s_primSumFrame = curFrame;
        if (s_primSumFrame != ~0ull && curFrame == s_primSumFrame)
        {
            s_primSumLastFrame = curFrame;
            const double area = static_cast<double>(std::max(0.0f, bboxMaxX - bboxMinX)) *
                                static_cast<double>(std::max(0.0f, bboxMaxY - bboxMinY));
            unsigned aMin = 255u, aMax = 0u;
            for (int i = 0; i < vertexCount; ++i)
            {
                const unsigned av = static_cast<unsigned>(vertices[i].a * 255.0f + 0.5f);
                aMin = std::min(aMin, av);
                aMax = std::max(aMax, av);
            }
            const uint32_t fbp = ctx.frame.fbp;
            const uint32_t tbp = ctx.tex0.tbp0;
            const uint32_t psm = ctx.tex0.psm;
            const uint32_t tw = static_cast<uint32_t>(state.textureWidth);
            const uint32_t th = static_cast<uint32_t>(state.textureHeight);
            const int tme = state.prim.tme ? 1 : 0;
            const int abe = state.prim.abe ? 1 : 0;
            const int atst = static_cast<int>(ctx.test & 0x1u);
            const int sprite = isSprite ? 1 : 0;
            PrimSumAgg *hit = nullptr;
            for (auto &a : s_primSumAggs)
            {
                if (a.fbp == fbp && a.tbp == tbp && a.psm == psm && a.tw == tw && a.th == th &&
                    a.tme == tme && a.abe == abe && a.atst == atst && a.sprite == sprite)
                {
                    hit = &a;
                    break;
                }
            }
            if (hit == nullptr)
            {
                PrimSumAgg a{};
                a.fbp = fbp; a.tbp = tbp; a.psm = psm; a.tw = tw; a.th = th;
                a.tme = tme; a.abe = abe; a.atst = atst; a.sprite = sprite;
                a.amin = 255u; a.amax = 0u;
                s_primSumAggs.push_back(a);
                hit = &s_primSumAggs.back();
            }
            ++hit->count;
            hit->areaSum += area;
            hit->maxArea = std::max(hit->maxArea, area);
            hit->amin = std::min(hit->amin, aMin);
            hit->amax = std::max(hit->amax, aMax);
        }
        else if (s_primSumFrame != ~0ull && s_primSumLastFrame == s_primSumFrame)
        {
            double bestTexArea = 0.0;
            for (const PrimSumAgg &a : s_primSumAggs)
                if (a.tme == 1)
                    bestTexArea = std::max(bestTexArea, a.areaSum);
            const double halfScreen = 0.5 * static_cast<double>(framebufferWidth) *
                                      static_cast<double>(framebufferHeight);
            if (bestTexArea >= halfScreen)
            {
                std::sort(s_primSumAggs.begin(), s_primSumAggs.end(),
                          [](const PrimSumAgg &x, const PrimSumAgg &y) { return x.areaSum > y.areaSum; });
                std::printf("[primsum] f=%llu groups=%zu bestTexArea=%.0f halfScreen=%.0f（按覆盖面积降序）\n",
                            (unsigned long long)s_primSumFrame, s_primSumAggs.size(), bestTexArea, halfScreen);
                for (const PrimSumAgg &a : s_primSumAggs)
                {
                    std::printf("[primsum]   fbp=%u tbp=0x%04x psm=0x%02x tw=%u th=%u tme=%d abe=%d atst=%d sprite=%d "
                                "n=%llu area=%.0f maxarea=%.0f alpha=%u..%u\n",
                                a.fbp, a.tbp, a.psm, a.tw, a.th, a.tme, a.abe, a.atst, a.sprite,
                                (unsigned long long)a.count, a.areaSum, a.maxArea, a.amin, a.amax);
                }
                std::fflush(stdout);
                ++s_primSumDumped;
                s_primSumFloor = s_primSumFrame + 30ull;
            }
            s_primSumAggs.clear();
            s_primSumFrame = ~0ull;
            s_primSumLastFrame = ~0ull;
        }
    }

    // [PROBE] TODO(remove) C-230：PS2X_GS_PRIMTBP=0x2bc0 时只打印该 tbp 且开启纹理的图元，
    // 每个 tick 仅第一条，用于把绘制与 [upw] 上传按帧号对齐。
    static const uint32_t s_primTbp = []
    {
        const char *v = std::getenv("PS2X_GS_PRIMTBP");
        return (v != nullptr) ? static_cast<uint32_t>(std::strtoul(v, nullptr, 0)) : 0xFFFFFFFFu;
    }();
    static uint64_t s_primTbpLastTick = ~0ull;
    const bool primTbpHit = (s_primTbp != 0xFFFFFFFFu) && (ctx.tex0.tbp0 == s_primTbp) &&
                            state.prim.tme && (batch.tick != s_primTbpLastTick);
    if (primTbpHit)
        s_primTbpLastTick = batch.tick;
    if (primLog || shouldPrimLogTick(batch.tick) || shouldPrimLogBurst() ||
        shouldPrimLog3d(ctx.frame.fbp) || primTbpHit ||
        shouldPrimLogRegion(batch.tick, bboxMinX, bboxMinY, bboxMaxX, bboxMaxY))
    {
        const float minX = bboxMinX, minY = bboxMinY, maxX = bboxMaxX, maxY = bboxMaxY;
        float minU = 1.0e9f, minV = 1.0e9f, maxU = -1.0e9f, maxV = -1.0e9f;
        for (int i = 0; i < vertexCount; ++i)
        {
            minU = std::min(minU, vertices[i].u);
            minV = std::min(minV, vertices[i].v);
            maxU = std::max(maxU, vertices[i].u);
            maxV = std::max(maxV, vertices[i].v);
        }
        std::printf("[gpu:prim] tick=%llu f=%llu fbp=%u fbw=%u psm=%u n=%d sprite=%d "
                    "scissor=%u,%u-%u,%u ofx=%.0f ofy=%.0f "
                    "tbp=0x%04x tbw=%u tw=%u th=%u tp=0x%02x tfx=%u tcc=%u "
                    "cbp=0x%04x cpsm=%u csm=%u csa=%u tme=%d "
                    "test=0x%llx fbmsk=0x%x fge=%d fogcol=%u,%u,%u "
                    "tex=%u/%dx%d abe=%u alpha=0x%llx fst=%d iip=%d fv=%u,%u,%u "
                    "pos=[%.1f,%.1f]-[%.1f,%.1f] uv=[%.3f,%.3f]-[%.3f,%.3f] "
                    "v0=(xyz=%.1f,%.1f,%.1f stq=%.4f,%.4f,%.4f rgba=%u,%u,%u,%u) "
                    "v1=(%.1f,%.1f stq=%.4f,%.4f,%.4f rgba=%u,%u,%u,%u) "
                    "v2=(xyz=%.1f,%.1f,%.1f stq=%.4f,%.4f,%.4f rgba=%u,%u,%u,%u)\n",
                    (unsigned long long)batch.tick,
                    (unsigned long long)GSCpuBackend::PresentCount(), (unsigned)ctx.frame.fbp,
                    (unsigned)ctx.frame.fbw, (unsigned)ctx.frame.psm,
                    vertexCount, isSprite ? 1 : 0,
                    (unsigned)ctx.scissor.x0, (unsigned)ctx.scissor.y0,
                    (unsigned)ctx.scissor.x1, (unsigned)ctx.scissor.y1,
                    ofx, ofy,
                    (unsigned)ctx.tex0.tbp0, (unsigned)ctx.tex0.tbw,
                    (unsigned)state.textureWidth, (unsigned)state.textureHeight,
                    (unsigned)ctx.tex0.psm, (unsigned)ctx.tex0.tfx, (unsigned)ctx.tex0.tcc,
                    (unsigned)ctx.tex0.cbp, (unsigned)ctx.tex0.cpsm,
                    (unsigned)ctx.tex0.csm, (unsigned)ctx.tex0.csa,
                    state.prim.tme ? 1 : 0,
                    (unsigned long long)ctx.test, (unsigned)ctx.frame.fbmsk,
                    (int)state.prim.fge, (unsigned)state.fogR, (unsigned)state.fogG, (unsigned)state.fogB,
                    textureId, decodedW, decodedH,
                    (unsigned)state.prim.abe, (unsigned long long)ctx.alpha,
                    (int)state.prim.fst, (int)state.prim.iip,
                    (unsigned)batch.vertices[0].fog, (unsigned)batch.vertices[1].fog, (unsigned)batch.vertices[2].fog,
                    minX, minY, maxX, maxY, minU, minV, maxU, maxV,
                    batch.vertices[0].x, batch.vertices[0].y, batch.vertices[0].z,
                    batch.vertices[0].s, batch.vertices[0].t, batch.vertices[0].q,
                    (unsigned)batch.vertices[0].r, (unsigned)batch.vertices[0].g,
                    (unsigned)batch.vertices[0].b, (unsigned)batch.vertices[0].a,
                    batch.vertices[1].x, batch.vertices[1].y,
                    batch.vertices[1].s, batch.vertices[1].t, batch.vertices[1].q,
                    (unsigned)batch.vertices[1].r, (unsigned)batch.vertices[1].g,
                    (unsigned)batch.vertices[1].b, (unsigned)batch.vertices[1].a,
                    batch.vertices[2].x, batch.vertices[2].y, batch.vertices[2].z,
                    batch.vertices[2].s, batch.vertices[2].t, batch.vertices[2].q,
                    (unsigned)batch.vertices[2].r, (unsigned)batch.vertices[2].g,
                    (unsigned)batch.vertices[2].b, (unsigned)batch.vertices[2].a);
        std::fflush(stdout);
    }

    // ---- 提交 GL ----
    // 混合需要目标色：先把本图元覆盖的区域复制到 scratch（ES2 不能采样当前 FBO）。
    bool useDstTexture = false;
    if (blendEnable)
    {
        int bx0 = 0x7FFFFFFF;
        int by0 = 0x7FFFFFFF;
        int bx1 = -0x7FFFFFFF;
        int by1 = -0x7FFFFFFF;
        for (int i = 0; i < vertexCount; ++i)
        {
            bx0 = std::min(bx0, static_cast<int>(std::floor(vertices[i].x)));
            by0 = std::min(by0, static_cast<int>(std::floor(vertices[i].y)));
            bx1 = std::max(bx1, static_cast<int>(std::ceil(vertices[i].x)));
            by1 = std::max(by1, static_cast<int>(std::ceil(vertices[i].y)));
        }
        bx0 = std::max(bx0, 0);
        by0 = std::max(by0, 0);
        bx1 = std::min(bx1, framebufferWidth);
        by1 = std::min(by1, framebufferHeight);
        bx0 = std::max<int>(bx0, ctx.scissor.x0);
        by0 = std::max<int>(by0, ctx.scissor.y0);
        bx1 = std::min<int>(bx1, static_cast<int>(ctx.scissor.x1) + 1);
        by1 = std::min<int>(by1, static_cast<int>(ctx.scissor.y1) + 1);
        if (bx1 > bx0 && by1 > by0)
            useDstTexture = copyTargetRegion(*target, bx0, by0, bx1 - bx0, by1 - by0);
    }

    bindFramebuffer(target->fboId);
    currentTargetId = target->fboId;
    rlViewport(0, 0, framebufferWidth, framebufferHeight);
    rlEnableScissorTest();
    rlScissor(ctx.scissor.x0, ctx.scissor.y0,
              static_cast<int>(ctx.scissor.x1) - static_cast<int>(ctx.scissor.x0) + 1,
              static_cast<int>(ctx.scissor.y1) - static_cast<int>(ctx.scissor.y0) + 1);

    // PS2 Z 语义：Z 越大越近；换算后 d=1-z/2^24，所以 GEQUAL→LEQUAL、GREATER→LESS。
    rlEnableDepthTest();
    switch (ztest)
    {
    case 2u: glDepthFunc(GL_LEQUAL); break;
    case 3u: glDepthFunc(GL_LESS); break;
    default: glDepthFunc(GL_ALWAYS); break;
    }
    // ZBUF.zmask 为 true 表示禁止写 Z。
    glDepthMask(ctx.zbuf.zmask ? GL_FALSE : GL_TRUE);

    // fbmsk 是逐位写掩码（1 = 不写），PS2 的位序与 32 位像素一致，
    // 正好可以用 glColorMask 表达：某通道掩码全为 0 才允许写。
    {
        const uint32_t fbmsk = ctx.frame.fbmsk;
        const bool writeRed = (fbmsk & 0x000000FFu) == 0u;
        const bool writeGreen = (fbmsk & 0x0000FF00u) == 0u;
        const bool writeBlue = (fbmsk & 0x00FF0000u) == 0u;
        const bool writeAlpha = (fbmsk & 0xFF000000u) == 0u;
        rlColorMask(writeRed, writeGreen, writeBlue, writeAlpha);
    }

    // 混合完全由 shader 计算，固定功能混合必须关闭。
    rlDisableColorBlend();

    rlDisableShader();
    rlEnableShader(shaderId);
    const float viewport[2] = {invWidth, invHeight};
    rlSetUniform(locViewport, viewport, RL_SHADER_UNIFORM_VEC2, 1);
    rlSetUniform(locUseTexture, &useTexture, RL_SHADER_UNIFORM_FLOAT, 1);
    const float texFunc = static_cast<float>(ctx.tex0.tfx);
    rlSetUniform(locTexFunc, &texFunc, RL_SHADER_UNIFORM_FLOAT, 1);
    const float textureHasAlpha = (ctx.tex0.tcc != 0u) ? 1.0f : 0.0f;
    rlSetUniform(locTextureHasAlpha, &textureHasAlpha, RL_SHADER_UNIFORM_FLOAT, 1);
    // [PROBE] PS2X_GS_NOFOG=1：强制关闭雾，用来判断画面是否被雾色覆盖。
    static const bool noFog = envFlag("PS2X_GS_NOFOG");
    const float fogEnable = (state.prim.fge && !noFog) ? 1.0f : 0.0f;
    rlSetUniform(locFogEnable, &fogEnable, RL_SHADER_UNIFORM_FLOAT, 1);
    const float fogColor[3] = {static_cast<float>(state.fogR) / 255.0f,
                               static_cast<float>(state.fogG) / 255.0f,
                               static_cast<float>(state.fogB) / 255.0f};
    rlSetUniform(locFogColor, fogColor, RL_SHADER_UNIFORM_VEC3, 1);
    const float alphaTestData[4] = {
        alphaTest ? 1.0f : 0.0f,
        static_cast<float>((ctx.test >> 1u) & 0x7u),
        static_cast<float>((ctx.test >> 4u) & 0xFFu) / 255.0f,
        0.0f};
    rlSetUniform(locAlphaTest, alphaTestData, RL_SHADER_UNIFORM_VEC4, 1);
    const float alphaFail = static_cast<float>(afail);
    rlSetUniform(locAlphaFail, &alphaFail, RL_SHADER_UNIFORM_FLOAT, 1);
    const float forceAlpha = (ctx.fba & 1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24 ? 1.0f : 0.0f;
    rlSetUniform(locForceAlpha, &forceAlpha, RL_SHADER_UNIFORM_FLOAT, 1);
    rlSetUniform(locWrapMode, &wrapMode, RL_SHADER_UNIFORM_FLOAT, 1);
    const float wrapMin[2] = {wrapMinU, wrapMinV};
    const float wrapMax[2] = {wrapMaxU, wrapMaxV};
    rlSetUniform(locWrapMin, wrapMin, RL_SHADER_UNIFORM_VEC2, 1);
    rlSetUniform(locWrapMax, wrapMax, RL_SHADER_UNIFORM_VEC2, 1);
    const float copyMode = 0.0f;
    rlSetUniform(locCopyMode, &copyMode, RL_SHADER_UNIFORM_FLOAT, 1);
    const float useDst = useDstTexture ? 1.0f : 0.0f;
    rlSetUniform(locUseDst, &useDst, RL_SHADER_UNIFORM_FLOAT, 1);
    const float pabe = state.pabe ? 1.0f : 0.0f;
    rlSetUniform(locPabe, &pabe, RL_SHADER_UNIFORM_FLOAT, 1);
    rlSetUniform(locFixAlpha, &blendFix, RL_SHADER_UNIFORM_FLOAT, 1);
    const float blendData[4] = {static_cast<float>(asel), static_cast<float>(bsel),
                                static_cast<float>(csel), static_cast<float>(dsel)};
    rlSetUniform(locBlend, blendData, RL_SHADER_UNIFORM_VEC4, 1);
    const float fbSize[2] = {static_cast<float>(framebufferWidth),
                             static_cast<float>(framebufferHeight)};
    rlSetUniform(locFbSize, fbSize, RL_SHADER_UNIFORM_VEC2, 1);
    // [PROBE] PS2X_GS_GPU_TESTCOLOR=1/2：让片元着色器直接输出常量色。
    // 1 = 所有图元；2 = 只对无纹理图元（用于确认"大三角形"到底有没有光栅化）。
    static const int testColorMode = []
    {
        const char *value = std::getenv("PS2X_GS_GPU_TESTCOLOR");
        return (value != nullptr) ? std::atoi(value) : 0;
    }();
    const bool forceThisPrim = (testColorMode == 1) || (testColorMode == 2 && !useTexture);
    const float forceColor[4] = {1.0f, 0.0f, 1.0f, forceThisPrim ? 1.0f : -1.0f};
    rlSetUniform(locForceColor, forceColor, RL_SHADER_UNIFORM_VEC4, 1);

    // 两个诊断默认关闭（正常运行时不该刷屏）：
    // - PS2X_GS_GPU_FSQ：全屏贴图图元打"源纹理中心像素 / 顶点 alpha / alpha test 判定 /
    //   混合因子"，CPU 同帧能显示、GL 全黑时用它区分是纹理黑、被 alpha test 丢弃，还是混合算成黑；
    // - PS2X_GS_GPU_PRESENTSTAT：每秒打印真正换屏的新画面数（回归时核对 30fps）。
    static const bool s_fsqProbe = envFlag("PS2X_GS_GPU_FSQ");
    static const bool s_presentStat = envFlag("PS2X_GS_GPU_PRESENTSTAT");
    static int s_fullscreenProbe = 0;
    const bool isFullscreenBlit = state.textureWidth >= 512 && state.prim.tme &&
                                  ctx.tex0.psm == GS_PSM_CT32 &&
                                  command.hasTexture && command.texturePixels && !command.texturePixels->empty();
    if (s_presentStat && isFullscreenBlit)
    {
        static uint64_t s_presentQuads = 0u;
        static uint64_t s_presentTicks = 0u;
        static uint64_t s_lastPresentTick = std::numeric_limits<uint64_t>::max();
        static auto s_presentLastTime = std::chrono::steady_clock::now();
        ++s_presentQuads;
        if (batch.tick != s_lastPresentTick)
        {
            s_lastPresentTick = batch.tick;
            ++s_presentTicks;
        }
        const auto presentNow = std::chrono::steady_clock::now();
        const auto presentElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(presentNow - s_presentLastTime).count();
        if (presentElapsed >= 1000)
        {
            RUNTIME_LOG("[present] dt=" << presentElapsed << "ms blitTicks=" << s_presentTicks
                                        << " blits=" << s_presentQuads << std::endl);
            s_presentTicks = 0u;
            s_presentQuads = 0u;
            s_presentLastTime = presentNow;
        }
    }
    if (s_fsqProbe && s_fullscreenProbe < 400 && isFullscreenBlit)
    {
        const int tw = static_cast<int>(command.textureWidth);
        const int th = static_cast<int>(command.textureHeight);
        const size_t center = (static_cast<size_t>(th / 2) * static_cast<size_t>(tw) +
                               static_cast<size_t>(tw / 2)) * 4u;
        const std::vector<uint8_t> &src = *command.texturePixels;
        const unsigned ta = (center + 3u < src.size()) ? src[center + 3u] : 0u;
        const unsigned tr = (center + 0u < src.size()) ? src[center + 0u] : 0u;
        const unsigned tg = (center + 1u < src.size()) ? src[center + 1u] : 0u;
        const unsigned tb = (center + 2u < src.size()) ? src[center + 2u] : 0u;
        const unsigned va = static_cast<unsigned>(std::lround(vertices[0].a * 255.0f));
        const unsigned modA = ctx.tex0.tcc != 0u
                                  ? std::min<unsigned>(255u, static_cast<unsigned>(ta) * va * 2u / 255u)
                                  : va;
        const unsigned atst = static_cast<unsigned>((ctx.test >> 1u) & 0x7u);
        const unsigned aref = static_cast<unsigned>((ctx.test >> 4u) & 0xFFu);
        const bool pass = !alphaTest ? true
                                     : (atst == 1u ? true
                                                   : (atst == 5u ? (modA >= aref) : true));
        std::printf("[gpu:fsq] tick=%llu tbp=0x%04x psm=0x%02x tex=%dx%d center=%u,%u,%u,%u "
                    "vtxA=%u modA=%u atst=%u aref=%u pass=%d abe=%u alpha=0x%llx "
                    "asel=%u bsel=%u csel=%u dsel=%u dst=%d "
                    "clamp=0x%llx wrap=%.0f uv=[%.3f,%.3f]-[%.3f,%.3f]\n",
                    (unsigned long long)batch.tick, (unsigned)ctx.tex0.tbp0, (unsigned)ctx.tex0.psm,
                    tw, th, tr, tg, tb, ta, va, modA, atst, aref, pass ? 1 : 0,
                    state.prim.abe ? 1u : 0u, (unsigned long long)ctx.alpha,
                    (unsigned)asel, (unsigned)bsel, (unsigned)csel, (unsigned)dsel,
                    useDstTexture ? 1 : 0,
                    (unsigned long long)ctx.clamp, wrapMode,
                    wrapMinU, wrapMinV, wrapMaxU, wrapMaxV);
        std::fflush(stdout);
        ++s_fullscreenProbe;
    }

    // 两个纹理单元都强制重新绑定，避免 rlgl 绑定缓存与实际 GL 状态不一致
    // （rlLoadTexture/rlUpdateTexture 内部直接 glBindTexture，不更新缓存）。
    rlActiveTextureSlot(1);
    rlDisableTexture();
    rlEnableTexture(useDstTexture ? target->scratchTextureId : rlGetTextureIdDefault());
    const int dstSamplerUnit = 1;
    rlSetUniform(locDstTexture, &dstSamplerUnit, RL_SHADER_UNIFORM_SAMPLER2D, 1);

    rlActiveTextureSlot(0);
    rlDisableTexture();
    rlEnableTexture(textureId);
    const int samplerUnit = 0;
    rlSetUniform(locTexture, &samplerUnit, RL_SHADER_UNIFORM_SAMPLER2D, 1);

    // GS 没有背面剔除。游戏下发的三角形在屏幕坐标(y 向下)里是顺时针，
    // 到 NDC(y 向上) 后仍是顺时针，会被 GL 默认的 CCW 正面 + 背面剔除整块剔掉
    // （影片、纯色面板都是这种 n=3 图元；我们自己拼的 sprite 是 CCW，所以没受影响）。
    glDisable(GL_CULL_FACE);

    submitVertices(vertices, vertexCount);

    frameDrawn = true;
    target->drewSincePresent = true;
    ++target->drawCount;
    ++target->drawsSincePresent;

    // [PROBE] PS2X_GS_GPU_GLSTATE=1：打印真实的 GL 状态，绕过 rlgl 的缓存判断。
    {
        static const bool stateProbe = envFlag("PS2X_GS_GPU_GLSTATE");
        static int stateBudget = 8;
        if (stateProbe && stateBudget > 0 && batch.tick >= 150u)
        {
            --stateBudget;
            GLint fbo = -1;
            GLint program = -1;
            GLint viewport[4] = {0, 0, 0, 0};
            GLint scissor[4] = {0, 0, 0, 0};
            GLboolean mask[4] = {0, 0, 0, 0};
            GLint attrEnabled[3] = {0, 0, 0};
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
            glGetIntegerv(GL_CURRENT_PROGRAM, &program);
            glGetIntegerv(GL_VIEWPORT, viewport);
            glGetIntegerv(GL_SCISSOR_BOX, scissor);
            glGetBooleanv(GL_COLOR_WRITEMASK, mask);
            glGetVertexAttribiv(static_cast<GLuint>(attrPosition), GL_VERTEX_ATTRIB_ARRAY_ENABLED, &attrEnabled[0]);
            glGetVertexAttribiv(static_cast<GLuint>(attrColor), GL_VERTEX_ATTRIB_ARRAY_ENABLED, &attrEnabled[1]);
            glGetVertexAttribiv(static_cast<GLuint>(attrTexCoord), GL_VERTEX_ATTRIB_ARRAY_ENABLED, &attrEnabled[2]);
            // 读回真实 uniform 与 VBO 内容：判断"数据有没有真的进管线"。
            GLfloat viewportUniform[2] = {0.0f, 0.0f};
            GLfloat useTextureUniform = -1.0f;
            GLfloat copyModeUniform = -1.0f;
            glGetUniformfv(shaderId, locViewport, viewportUniform);
            glGetUniformfv(shaderId, locUseTexture, &useTextureUniform);
            glGetUniformfv(shaderId, locCopyMode, &copyModeUniform);
            // 顶点内容直接用 submitVertices 留下的 CPU 副本（GLES2 不能回读 VBO）。
            const GlVertex *vboReadback = lastVertices;
            std::printf("[gpu:state] tick=%llu expectFbo=%u fbo=%d prog=%d(sid=%u) vp=%d,%d,%d,%d scissor=%d,%d,%d,%d "
                        "mask=%d%d%d%d blend=%d depth=%d attr=%d%d%d vao=%u/%d vbo=%u err=%u sprite=%d n=%d "
                        "uViewport=%.6f,%.6f uUseTex=%.1f uCopy=%.1f v0=(%.1f,%.1f,%.1f c=%.3f,%.3f,%.3f,%.3f)\n",
                        (unsigned long long)batch.tick, target->fboId, (int)fbo, (int)program, shaderId,
                        viewport[0], viewport[1], viewport[2], viewport[3],
                        scissor[0], scissor[1], scissor[2], scissor[3],
                        mask[0], mask[1], mask[2], mask[3],
                        glIsEnabled(GL_BLEND), glIsEnabled(GL_DEPTH_TEST),
                        attrEnabled[0], attrEnabled[1], attrEnabled[2],
                        vaoId, useVao ? 1 : 0, vboId,
                        glGetError(), isSprite ? 1 : 0, vertexCount,
                        viewportUniform[0], viewportUniform[1], useTextureUniform, copyModeUniform,
                        vboReadback[0].x, vboReadback[0].y, vboReadback[0].w,
                        vboReadback[0].r, vboReadback[0].g, vboReadback[0].b, vboReadback[0].a);
            std::fflush(stdout);
        }
    }

    // [PROBE] PS2X_GS_GPU_PIXTRACE="tick,x,y"：图元提交后立刻读回该像素，
    // 区分"没画进去"和"画进去后被覆盖/混合成黑"。
    {
        static const char *spec = std::getenv("PS2X_GS_GPU_PIXTRACE");
        static const bool enabled = (spec != nullptr && spec[0] != '\0');
        static const uint64_t traceTick = enabled ? std::strtoull(spec, nullptr, 0) : 0u;
        static int traceX = 0;
        static int traceY = 0;
        static bool parsed = false;
        static int budget = 16;
        if (enabled && !parsed)
        {
            parsed = true;
            const char *comma1 = std::strchr(spec, ',');
            const char *comma2 = (comma1 != nullptr) ? std::strchr(comma1 + 1, ',') : nullptr;
            if (comma1 != nullptr && comma2 != nullptr)
            {
                traceX = std::atoi(comma1 + 1);
                traceY = std::atoi(comma2 + 1);
            }
        }
        float tMinX = vertices[0].x;
        float tMaxX = tMinX;
        float tMinY = vertices[0].y;
        float tMaxY = tMinY;
        for (int i = 1; i < vertexCount; ++i)
        {
            tMinX = std::min(tMinX, vertices[i].x);
            tMaxX = std::max(tMaxX, vertices[i].x);
            tMinY = std::min(tMinY, vertices[i].y);
            tMaxY = std::max(tMaxY, vertices[i].y);
        }
        if (enabled && budget > 0 && batch.tick == traceTick && !isSprite &&
            (float)traceX >= tMinX && (float)traceX <= tMaxX &&
            (float)traceY >= tMinY && (float)traceY <= tMaxY)
        {
            void *pixels = rlReadTexturePixels(target->textureId, target->width, target->height,
                                               RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
            if (pixels != nullptr)
            {
                const auto *bytes = static_cast<const uint8_t *>(pixels);
                const size_t offset = (static_cast<size_t>(traceY) * static_cast<size_t>(target->width) +
                                       static_cast<size_t>(traceX)) * 4u;
                // [PROBE] 同时取出本次图元的前三个顶点与片元相关 uniform，
                // 用于区分"顶点色/属性读错"与"着色器把颜色算没了"。
                const GlVertex *vtx = lastVertices;
                GLfloat atest[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                GLfloat useDstU = -1.0f;
                GLfloat forceAlphaU = -1.0f;
                glGetUniformfv(shaderId, locAlphaTest, atest);
                glGetUniformfv(shaderId, locUseDst, &useDstU);
                glGetUniformfv(shaderId, locForceAlpha, &forceAlphaU);
                GLfloat forceU = -1.0f;
                GLfloat useTexU = -1.0f;
                GLint pixFbo = 0;
                glGetUniformfv(shaderId, locForceColor + 3, &forceU);
                glGetUniformfv(shaderId, locUseTexture, &useTexU);
                glGetIntegerv(GL_FRAMEBUFFER_BINDING, &pixFbo);
                // 在"这一笔刚画完"的瞬间落图，避免被后续图元覆盖后误判。
                rlDrawRenderBatchActive();
                {
                    char pixPath[96];
                    std::snprintf(pixPath, sizeof(pixPath), "/tmp/ps2x_pix_%llu_%d.png",
                                  (unsigned long long)batch.tick, 16 - budget);
                    void *dump = rlReadTexturePixels(target->textureId, target->width, target->height,
                                                     RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
                    if (dump != nullptr)
                    {
                        Image img = {0};
                        img.data = dump;
                        img.width = target->width;
                        img.height = target->height;
                        img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                        img.mipmaps = 1;
                        ExportImage(img, pixPath);
                        MemFree(dump);
                    }
                }
                GLint attachTex = 0;
                GLint fboStatus = 0;
                glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                      GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &attachTex);
                fboStatus = static_cast<GLint>(glCheckFramebufferStatus(GL_FRAMEBUFFER));
                std::printf("[gpu:pix] tick=%llu px=(%d,%d) rgba=%u,%u,%u,%u sprite=%d tme=%d abe=%d tbp=0x%04x "
                            "v0=(%.0f,%.0f,%.2f|c%.3f,%.3f,%.3f,%.3f) v2=(%.0f,%.0f,%.2f|c%.3f,%.3f,%.3f,%.3f) "
                            "atest=%.0f,%.0f,%.3f useDst=%.0f fbA=%.0f blend=%d useTexU=%.0f forceA=%.0f fbo=%d n=%d "
                            "tgt=fbp%u/fbw%u/psm%u/%dx%d tex=%u attach=%d status=0x%x\n",
                            (unsigned long long)batch.tick, traceX, traceY,
                            (unsigned)bytes[offset + 0u], (unsigned)bytes[offset + 1u],
                            (unsigned)bytes[offset + 2u], (unsigned)bytes[offset + 3u],
                            isSprite ? 1 : 0, state.prim.tme ? 1 : 0, state.prim.abe ? 1 : 0,
                            (unsigned)ctx.tex0.tbp0,
                            vtx[0].x, vtx[0].y, vtx[0].w, vtx[0].r, vtx[0].g, vtx[0].b, vtx[0].a,
                            vtx[2].x, vtx[2].y, vtx[2].w, vtx[2].r, vtx[2].g, vtx[2].b, vtx[2].a,
                            atest[0], atest[1], atest[2], useDstU, forceAlphaU,
                            glIsEnabled(GL_BLEND), useTexU, forceU, pixFbo, vertexCount,
                            (unsigned)target->fbp, (unsigned)target->fbw, (unsigned)target->psm,
                            target->width, target->height, target->textureId, attachTex,
                            (unsigned)fboStatus);
                std::fflush(stdout);
                MemFree(pixels);
                resyncFramebufferBinding();
                --budget;
            }
        }
    }

    ++drawnPrimitives;

    const bool spikeLog = primSpikeBudget > 0;
    if (spikeLog)
        --primSpikeBudget;
    if (verbose || spikeLog)
    {
        static uint64_t s_logCount = 0u;
        if (spikeLog || s_logCount < 64u)
        {
            ++s_logCount;
            RUNTIME_LOG("[gpu:prim] type=" << static_cast<uint32_t>(state.prim.type)
                                           << " tex=" << static_cast<uint32_t>(useTexture)
                                           << " blend=" << static_cast<uint32_t>(blendEnable)
                                           << " fb=" << ctx.frame.fbp
                                           << " fbw=" << static_cast<uint32_t>(ctx.frame.fbw)
                                           << " psm=" << static_cast<uint32_t>(ctx.frame.psm)
                                           << " scissor=" << ctx.scissor.x0 << "," << ctx.scissor.y0
                                           << "-" << ctx.scissor.x1 << "," << ctx.scissor.y1
                                           << " tbp=" << static_cast<uint32_t>(ctx.tex0.tbp0)
                                           << " tpsm=" << static_cast<uint32_t>(ctx.tex0.psm)
                                           << " tw=" << state.textureWidth
                                           << " th=" << state.textureHeight
                                           << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                                           << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                                           << " v0=" << batch.vertices[0].x << "," << batch.vertices[0].y
                                           << "," << batch.vertices[0].z << "," << batch.vertices[0].q
                                           << " stq0=" << batch.vertices[0].s << "," << batch.vertices[0].t
                                           << " uv0=" << vertices[0].u << "," << vertices[0].v
                                           << " rgba0=" << vertices[0].r << "," << vertices[0].g
                                           << "," << vertices[0].b << "," << vertices[0].a
                                           << " v1=" << batch.vertices[1].x << "," << batch.vertices[1].y
                                           << " v2=" << batch.vertices[2].x << "," << batch.vertices[2].y
                                           << std::endl);
        }
    }
}

void GsGlRenderer::clearTarget(const GSContext &context, uint32_t rgba)
{
    Target *target = acquireTarget(context.frame);
    if (target == nullptr)
        return;
    bindFramebuffer(target->fboId);
    currentTargetId = target->fboId;
    rlViewport(0, 0, target->width, target->height);
    rlEnableScissorTest();
    rlScissor(context.scissor.x0, context.scissor.y0,
              static_cast<int>(context.scissor.x1) - static_cast<int>(context.scissor.x0) + 1,
              static_cast<int>(context.scissor.y1) - static_cast<int>(context.scissor.y0) + 1);
    rlClearColor(static_cast<unsigned char>(rgba & 0xFFu),
                 static_cast<unsigned char>((rgba >> 8u) & 0xFFu),
                 static_cast<unsigned char>((rgba >> 16u) & 0xFFu),
                 static_cast<unsigned char>((rgba >> 24u) & 0xFFu));
    const uint32_t fbmsk = context.frame.fbmsk;
    rlColorMask((fbmsk & 0x000000FFu) == 0u,
                (fbmsk & 0x0000FF00u) == 0u,
                (fbmsk & 0x00FF0000u) == 0u,
                (fbmsk & 0xFF000000u) == 0u);
    glDepthMask(GL_TRUE);
    rlClearScreenBuffers();
    rlColorMask(true, true, true, true);
    rlDisableScissorTest();
    frameDrawn = true;
    ++target->clearsSincePresent;
    ++clearCount;
}

void GsGlRenderer::dumpTargets(uint64_t tick)
{
    for (auto &target : targets)
    {
        if (!target.used)
            continue;
        void *pixels = rlReadTexturePixels(target.textureId, target.width, target.height,
                                           RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
        if (pixels == nullptr)
            continue;

        Image image{};
        image.data = pixels;
        image.width = target.width;
        image.height = target.height;
        image.mipmaps = 1;
        image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        const std::string path = "/tmp/ps2x_gpu_" + std::to_string(tick) +
                                 "_fbp" + std::to_string(target.fbp) +
                                 "_" + std::to_string(target.width) + "x" + std::to_string(target.height) +
                                 ".png";
        ExportImage(image, path.c_str());
        MemFree(pixels);
        resyncFramebufferBinding();
        RUNTIME_LOG("[gpu:dump] tick=" << tick
                                       << " fbp=" << target.fbp
                                       << " path=" << path
                                       << std::endl);
    }
    if (texDumpRemaining > 0)
    {
        int dumped = 0;
        for (auto &entry : textures)
        {
            if (!entry.used || dumped >= texDumpRemaining)
                continue;
            void *pixels = rlReadTexturePixels(entry.id, entry.width, entry.height,
                                               RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
            if (pixels == nullptr)
                continue;
            Image image{};
            image.data = pixels;
            image.width = entry.width;
            image.height = entry.height;
            image.mipmaps = 1;
            image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
            const std::string path = "/tmp/ps2x_gputex_" + std::to_string(tick) + "_" +
                                     std::to_string(texDumpWritten) + "_" +
                                     std::to_string(entry.width) + "x" + std::to_string(entry.height) + ".png";
            ExportImage(image, path.c_str());
            MemFree(pixels);
            resyncFramebufferBinding();
            RUNTIME_LOG("[gpu:texdump] tick=" << tick
                                              << " idx=" << texDumpWritten
                                              << " size=" << entry.width << "x" << entry.height
                                              << " path=" << path
                                              << std::endl);
            ++texDumpWritten;
            ++dumped;
        }
        // 每个 dump tick 都抓一批（数量由 PS2X_GS_GPU_TEXDUMP 控制），便于对比不同界面。
    }
    ++dumpedTicks;
}

// 游戏线程在 VRAM 写入完成的瞬间解码好的区域，按命令顺序写进同名 target。
// 渲染线程不再读实时 VRAM：那样会读到游戏线程下一帧写了一半的内容（半帧/撕裂）。
void GsGlRenderer::uploadRegion(const GsRegionUpload &region)
{
    if (region.w <= 0 || region.h <= 0)
        return;

    const uint32_t fbw = std::max<uint32_t>(region.fbw, 1u);
    Target *target = nullptr;
    for (Target &entry : targets)
    {
        if (entry.used && entry.fbp == region.fbp && entry.fbw == fbw && entry.psm == region.psm)
        {
            target = &entry;
            break;
        }
    }
    if (target == nullptr)
    {
        if (!region.createTarget)
            return;
        target = ensureTarget(region.fbp, fbw, region.psm);
        if (target == nullptr)
            return;
    }

    const size_t expected = static_cast<size_t>(region.w) * static_cast<size_t>(region.h) * 4u;
    if (region.rgba.size() < expected)
        return;

    int x = region.x;
    int y = region.y;
    int w = region.w;
    int h = region.h;
    if (x < 0)
    {
        w += x;
        x = 0;
    }
    if (y < 0)
    {
        h += y;
        y = 0;
    }
    w = std::min(w, target->width - x);
    h = std::min(h, target->height - y);
    if (w <= 0 || h <= 0)
        return;

    const uint8_t *pixels = region.rgba.data();
    if (w != region.w || h != region.h || x != region.x || y != region.y)
    {
        uploadScratch.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
        for (int row = 0; row < h; ++row)
        {
            const int srcRow = y - region.y + row;
            const int srcCol = x - region.x;
            std::memcpy(uploadScratch.data() + static_cast<size_t>(row) * static_cast<size_t>(w) * 4u,
                        region.rgba.data() +
                            (static_cast<size_t>(srcRow) * static_cast<size_t>(region.w) +
                             static_cast<size_t>(srcCol)) * 4u,
                        static_cast<size_t>(w) * 4u);
        }
        pixels = uploadScratch.data();
    }

    rlUpdateTexture(target->textureId, x, y, w, h,
                    RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, pixels);
    ++targetUploads;
}

// 上屏。GL 目标是唯一来源；只有在 GL 侧完全没有这个 target（说明这一帧没有任何
// GL 绘制，例如纯视频/整屏 blit）时才用 Present 时刻的 VRAM 快照建一张兜底。
void GsGlRenderer::presentTarget(const GSGpuBackend::Command &command)
{
    ++presents;
    if ((!dumpPresent && !displayPresent) ||
        command.presentWidth == 0u || command.presentHeight == 0u)
        return;

    // 精确匹配 (fbp, fbw, psm)：只按 fbp 选会命中孪生 target（同 fbp 不同 fbw/psm）。
    Target *target = nullptr;
    for (auto &entry : targets)
    {
        if (entry.used && entry.fbp == command.presentFrame.fbp &&
            entry.fbw == command.presentFrame.fbw && entry.psm == command.presentFrame.psm)
        {
            target = &entry;
            break;
        }
    }

    bool createdFromSnapshot = false;
    if (target == nullptr && !command.presentSourcePixels.empty())
    {
        target = ensureTarget(command.presentFrame.fbp, command.presentFrame.fbw, command.presentFrame.psm);
        if (target != nullptr)
        {
            GsRegionUpload region{};
            region.fbp = target->fbp;
            region.fbw = target->fbw;
            region.psm = target->psm;
            region.x = static_cast<int>(command.presentOriginX);
            region.y = static_cast<int>(command.presentOriginY);
            region.w = static_cast<int>(command.presentWidth);
            region.h = static_cast<int>(command.presentHeight);
            region.rgba = command.presentSourcePixels;
            uploadRegion(region);
            createdFromSnapshot = true;
        }
    }
    if (target == nullptr)
    {
        RUNTIME_LOG("[gpu:present] tick=" << command.presentTick
                                          << " fbp=" << command.presentFrame.fbp
                                          << " fbw=" << command.presentFrame.fbw
                                          << " psm=" << static_cast<uint32_t>(command.presentFrame.psm)
                                          << " no target" << std::endl);
        return;
    }

    const int x = std::min<int>(static_cast<int>(command.presentOriginX), target->width);
    const int y = std::min<int>(static_cast<int>(command.presentOriginY), target->height);
    const int width = std::min<int>(static_cast<int>(command.presentWidth), target->width - x);
    const int height = std::min<int>(static_cast<int>(command.presentHeight), target->height - y);
    if (width <= 0 || height <= 0)
        return;

    // [PROBE] 上次上屏以来这个 target 收到多少图元/清除：区分"没画"和"画了但黑"。
    const uint32_t lastDraws = target->drawsSincePresent;
    const uint32_t lastClears = target->clearsSincePresent;
    target->drawsSincePresent = 0u;
    target->clearsSincePresent = 0u;

    // [PROBE] 直接读 target 的几个点：区分"GL 根本没画进去"和"画了但上屏拷贝丢内容"。
    // 只在 dump 帧做，避免每次都触发 GPU 同步。
    const bool wantDumpPng = dumpPresent && presentDumps < presentDumpLimit &&
                             command.presentTick != 0u &&
                             (inDumpRange(command.presentTick) ||
                              (command.presentTick % presentDumpInterval) == 0u);
    static int s_targetProbeCount = 0;
    char targetPoints[160] = {0};
    if (wantDumpPng && s_targetProbeCount < 40)
    {
        bindFramebuffer(target->fboId);
        const int pxs[4][2] = {
            {x + width / 4, y + height / 4},
            {x + width * 3 / 4, y + height / 4},
            {x + width / 4, y + height * 3 / 4},
            {x + width * 3 / 4, y + height * 3 / 4},
        };
        int written = 0;
        for (int i = 0; i < 4; ++i)
        {
            unsigned char p[4] = {0u, 0u, 0u, 0u};
            glReadPixels(pxs[i][0], pxs[i][1], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
            written += std::snprintf(targetPoints + written, sizeof(targetPoints) - static_cast<size_t>(written),
                                     "%s%u,%u,%u", i == 0 ? "" : ";",
                                     (unsigned)p[0], (unsigned)p[1], (unsigned)p[2]);
        }
        ++s_targetProbeCount;
    }

    if (displayPresent)
    {
        if (!publishToDisplay(*target, x, y, width, height))
        {
            presentedView = GsGpuPresentView{};
            hasPresentedView = false;
        }
    }

    const bool wantPng = wantDumpPng;
    if (!wantPng)
        return;

    // 直接上屏时 dump 真正交给窗口的那张纹理，避免"target 对但上屏错"被漏掉。
    void *pixels = nullptr;
    int readWidth = target->width;
    int readHeight = target->height;
    int cropX = x;
    int cropY = y;
    if (displayPresent && lastPublishedTextureId != 0u)
    {
        pixels = rlReadTexturePixels(lastPublishedTextureId, width, height,
                                     RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
        readWidth = width;
        readHeight = height;
        cropX = 0;
        cropY = 0;
    }
    else
    {
        pixels = rlReadTexturePixels(target->textureId, target->width, target->height,
                                     RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    }
    if (pixels == nullptr)
        return;
    // 读回内部直接绑过 FBO，必须让 rlgl 缓存与真实绑定回到 0。
    resyncFramebufferBinding();

    std::vector<uint8_t> cropped(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
    const auto *src = static_cast<const uint8_t *>(pixels);
    for (int row = 0; row < height; ++row)
    {
        std::memcpy(cropped.data() + static_cast<size_t>(row) * static_cast<size_t>(width) * 4u,
                    src + static_cast<size_t>(cropY + row) * static_cast<size_t>(readWidth) * 4u +
                        static_cast<size_t>(cropX) * 4u,
                    static_cast<size_t>(width) * 4u);
    }
    MemFree(pixels);

    Image image{};
    image.data = cropped.data();
    image.width = width;
    image.height = height;
    image.mipmaps = 1;
    image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    const std::string path = "/tmp/ps2x_gpu_frame_" + std::to_string(command.presentTick) + ".png";
    ExportImage(image, path.c_str());

    // CPU 成品帧来自同一条 Present 命令（同一次 Present 调用），
    // 和 GPU 帧严格对应同一 tick，不依赖主线程/游戏线程的调度时机。
    const std::vector<uint8_t> *cpuPixels = &command.presentCpuPixels;
    int maxDiff = 0;
    size_t diffPixels = 0u;
    if (cpuPixels != nullptr && !cpuPixels->empty())
    {
        std::vector<uint8_t> cpuCropped(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, 0u);
        const size_t cpuStride = static_cast<size_t>(kPresentStride) * 4u;
        const size_t available = cpuPixels->size();
        for (int row = 0; row < height; ++row)
        {
            const size_t srcOffset = static_cast<size_t>(row) * cpuStride;
            if (srcOffset + static_cast<size_t>(width) * 4u > available)
                break;
            std::memcpy(cpuCropped.data() + static_cast<size_t>(row) * static_cast<size_t>(width) * 4u,
                        cpuPixels->data() + srcOffset,
                        static_cast<size_t>(width) * 4u);
        }
        // 数值对拍：GPU 帧 vs CPU 参考帧，同一 tick、同一裁剪。
        for (size_t i = 0u; i + 3u < cropped.size(); i += 4u)
        {
            const int dr = std::abs(static_cast<int>(cropped[i]) - static_cast<int>(cpuCropped[i]));
            const int dg = std::abs(static_cast<int>(cropped[i + 1u]) - static_cast<int>(cpuCropped[i + 1u]));
            const int db = std::abs(static_cast<int>(cropped[i + 2u]) - static_cast<int>(cpuCropped[i + 2u]));
            const int d = std::max(dr, std::max(dg, db));
            maxDiff = std::max(maxDiff, d);
            if (d > 2)
                ++diffPixels;
        }
        Image cpuImage{};
        cpuImage.data = cpuCropped.data();
        cpuImage.width = width;
        cpuImage.height = height;
        cpuImage.mipmaps = 1;
        cpuImage.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        const std::string cpuPath = "/tmp/ps2x_cpu_frame_" + std::to_string(command.presentTick) + ".png";
        ExportImage(cpuImage, cpuPath.c_str());
    }

    ++presentDumps;
    uint64_t sumR = 0u;
    uint64_t sumG = 0u;
    uint64_t sumB = 0u;
    for (size_t i = 0u; i + 3u < cropped.size(); i += 4u)
    {
        sumR += cropped[i + 0u];
        sumG += cropped[i + 1u];
        sumB += cropped[i + 2u];
    }
    const uint64_t pixelCount = cropped.size() / 4u;
    const bool targetDrew = target->drewSincePresent;
    std::string targetList;
    for (auto &entry : targets)
    {
        if (!entry.used)
            continue;
        targetList += " {fbp=" + std::to_string(entry.fbp) +
                      ",fbw=" + std::to_string(entry.fbw) +
                      ",psm=" + std::to_string(static_cast<int>(entry.psm)) +
                      "," + std::to_string(entry.width) + "x" + std::to_string(entry.height) +
                      ",drew=" + (entry.drewSincePresent ? "1" : "0") +
                      ",n=" + std::to_string(entry.drawCount) + "}";
        entry.drewSincePresent = false;
    }

    RUNTIME_LOG("[gpu:present] tick=" << command.presentTick
                                      << " fbp=" << command.presentFrame.fbp
                                      << " fbw=" << command.presentFrame.fbw
                                      << " size=" << width << "x" << height
                                      << " origin=" << x << "," << y
                                      << " drew=" << (targetDrew ? 1 : 0)
                                      << " lastDraws=" << lastDraws
                                      << " lastClears=" << lastClears
                                      << " targetPx=" << (targetPoints[0] != '\0' ? targetPoints : "-")
                                      << " snapshot=" << (createdFromSnapshot ? 1 : 0)
                                      << " incomplete=" << (command.presentIncomplete ? 1 : 0)
                                      << " avg=" << (pixelCount != 0u ? sumR / pixelCount : 0u)
                                      << "," << (pixelCount != 0u ? sumG / pixelCount : 0u)
                                      << "," << (pixelCount != 0u ? sumB / pixelCount : 0u)
                                      << " maxDiff=" << maxDiff
                                      << " diffPx=" << diffPixels << "/" << pixelCount
                                      << " targets=" << targetList
                                      << " path=" << path << std::endl);
}

bool GsGlRenderer::takePresentedTexture(GsGpuPresentView &out)
{
    if (!hasPresentedView)
        return false;
    // 粘滞：窗口 60fps 重绘、游戏 Present 可能更慢。若每次取走就失效，
    // 没等到新 Present 的窗口帧就会退回 CPU 帧，形成 CPU/GL 交替闪烁。
    // 这里保留上一张有效 GL 画面，直到新的 Present 覆盖或明确判定不可信。
    out = presentedView;
    return out.textureId != 0u && out.width > 0 && out.height > 0;
}

void GsGlRenderer::flushTick()
{
    if (!hasTick)
        return;
    if (dumpPng && dumpedTicks < dumpLimit &&
        (inDumpRange(currentTick) || (currentTick % dumpInterval) == 0u))
        dumpTargets(currentTick);
    hasTick = false;
}

void GsGlRenderer::endCommands()
{
    rlDisableShader();
    rlColorMask(true, true, true, true);
    rlActiveTextureSlot(0);
    rlDisableTexture();
    rlActiveTextureSlot(1);
    rlDisableTexture();
    // 必须无条件解绑：rlDisableFramebuffer 走 rlgl 缓存，缓存一旦失真就会把
    // 主线程的窗口绘制也画进这张 target（并形成自采样），表现为"窗口看不到内容"。
    bindFramebuffer(0u);
    rlViewport(0, 0, rlGetFramebufferWidth(), rlGetFramebufferHeight());
    rlDisableScissorTest();
    rlDisableColorBlend();
    rlDisableDepthTest();
}

#endif // !PLATFORM_VITA

GsBackendCapabilities GSGpuBackend::Capabilities() const
{
    GsBackendCapabilities caps{};
    caps.name = "gl";
    // target 现在带深度 renderbuffer，ZTST/ZBUF 已在 drawPrimitive 里映射到 GL 深度状态。
    caps.depthTest = true;
    return caps;
}

GSGpuBackend::GSGpuBackend()
    : m_cpu(std::make_unique<GSCpuBackend>())
{
    g_activeGpuBackend.store(this, std::memory_order_release);
}

GSGpuBackend::~GSGpuBackend()
{
    GSGpuBackend *expected = this;
    g_activeGpuBackend.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

void GSGpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    m_vram = vram;
    m_vramSize = vramSize;
    m_cpu->Initialize(vram, vramSize);
    // CPU 参考后端：只在需要逐像素对拍（PS2X_GS_GPU_PRESENT）或显式要求时
    // 才完整光栅化。平时只保留 VRAM/传输跟踪，光栅化完全交给 GL。
    m_cpuReference = envFlag("PS2X_GS_GPU_CPUREF") || envFlag("PS2X_GS_GPU_PRESENT");
    RUNTIME_LOG("[gpu:cpuref] enabled=" << (m_cpuReference ? 1 : 0) << std::endl);
}

void GSGpuBackend::Reset()
{
    m_recordedPrimitives = 0u;
    m_frameDropped = false;
    m_transferActive = false;
    m_textureSnapshots.clear();
    m_textureSnapshotOrder.clear();
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_queuedBytes = 0u;
        m_countedTextures.clear();
        m_peakQueueDepth = 0u;
        m_peakQueuedBytes = 0u;
        m_droppedByCount = 0u;
        m_droppedByBytes = 0u;
    }
    {
        std::lock_guard<std::mutex> lock(m_flipMutex);
        m_hasCachedPresent = false;
        m_flipSerial = 0u;
        m_lastFlipTick = ~0ull;
    }
    m_cpu->Reset();
}

// 纹理采样必须用提交那一刻的数据：GL 线程稍后才执行命令，那时游戏线程
// 可能已经在写下一帧的 VRAM/纹理缓存。这里把 CPU 后端已解码好的 RGBA
// 拷成不可变快照，按 (slot, serial) 复用，避免同一纹理每图元重复拷贝。
bool GSGpuBackend::SnapshotTexture(const GSContext &context, const GSTex0Reg &tex0, const GSTexaReg &texa,
                                   int width, int height, uint64_t &keyOut,
                                   std::shared_ptr<const std::vector<uint8_t>> &pixelsOut,
                                   uint32_t &outWidth, uint32_t &outHeight)
{
    GSCpuBackend::GpuTextureView view;
    if (!m_cpu->AcquireGpuTexture(context, tex0, texa, width, height, view) ||
        view.rgba == nullptr || view.width <= 0 || view.height <= 0)
    {
        return false;
    }

    const uint64_t key = (static_cast<uint64_t>(view.slot) << 40u) |
                         (static_cast<uint64_t>(view.serial) << 1u);
    auto it = m_textureSnapshots.find(key);
    if (it != m_textureSnapshots.end())
    {
        pixelsOut = it->second;
    }
    else
    {
        const size_t bytes = static_cast<size_t>(view.width) * static_cast<size_t>(view.height) * 4u;
        auto snapshot = std::make_shared<std::vector<uint8_t>>(bytes);
        std::memcpy(snapshot->data(), view.rgba, bytes);
        // [PROBE] 快照本身是否就是黑的：区分"取纹理这一步错"和"GL 采样/混合错"。
        static int s_snapshotProbe = 0;
        if (s_snapshotProbe < 60 && view.width >= 256 && tex0.psm == GS_PSM_CT32)
        {
            uint64_t sr = 0u, sg = 0u, sb = 0u;
            for (size_t i = 0u; i + 3u < bytes; i += 4u)
            {
                sr += snapshot->data()[i];
                sg += snapshot->data()[i + 1u];
                sb += snapshot->data()[i + 2u];
            }
            const uint64_t n = bytes / 4u;
            std::printf("[gpu:tex] slot=%u serial=%llu %dx%d tbp=0x%04x psm=0x%02x avg=%llu,%llu,%llu\n",
                        (unsigned)view.slot, (unsigned long long)view.serial,
                        view.width, view.height, (unsigned)tex0.tbp0, (unsigned)tex0.psm,
                        (unsigned long long)(n ? sr / n : 0u), (unsigned long long)(n ? sg / n : 0u),
                        (unsigned long long)(n ? sb / n : 0u));
            std::fflush(stdout);
            ++s_snapshotProbe;
        }
        m_textureSnapshots.emplace(key, snapshot);
        m_textureSnapshotOrder.push_back(key);
        // 缓存上限：命令持有 shared_ptr，淘汰旧条目不会让在途命令悬空。
        while (m_textureSnapshotOrder.size() > 192u)
        {
            m_textureSnapshots.erase(m_textureSnapshotOrder.front());
            m_textureSnapshotOrder.pop_front();
        }
        pixelsOut = std::move(snapshot);
    }

    keyOut = key;
    outWidth = static_cast<uint32_t>(view.width);
    outHeight = static_cast<uint32_t>(view.height);
    return true;
}

// 一次 VRAM 写入完成时，把目标区域按当时的 VRAM 解码成 RGBA8 并入队。
// 这样 GL 目标的内容演化与 GS 命令流严格同序，不依赖渲染线程的调度时机。
void GSGpuBackend::QueueRegionUpload(uint32_t dbp, uint32_t dbw, uint8_t dpsm,
                                     int x, int y, int w, int h, bool createTarget)
{
#if !defined(PLATFORM_VITA)
    if (m_vram == nullptr || w <= 0 || h <= 0)
        return;
    // 只处理帧缓冲格式；T8/T4 等纹理格式由 CPU 解码缓存负责（采样时按 serial 快照）。
    if (dpsm != GS_PSM_CT32 && dpsm != GS_PSM_CT24 &&
        dpsm != GS_PSM_CT16 && dpsm != GS_PSM_CT16S)
    {
        return;
    }

    GSFrameReg frame{};
    frame.fbp = dbp >> 5u;
    frame.fbw = std::max<uint32_t>(dbw, 1u);
    frame.psm = dpsm;

    Command command;
    command.kind = Command::Kind::UploadRegion;
    command.region.fbp = frame.fbp;
    command.region.fbw = frame.fbw;
    command.region.psm = dpsm;
    command.region.x = x;
    command.region.y = y;
    command.region.w = w;
    command.region.h = h;
    command.region.createTarget = createTarget;
    decodeFrameFromVram(m_vram, m_vramSize, frame, x, y, w, h, command.region.rgba);
    Enqueue(std::move(command));
#else
    (void)dbp; (void)dbw; (void)dpsm; (void)x; (void)y; (void)w; (void)h; (void)createTarget;
#endif
}

void GSGpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    const auto submitStart = std::chrono::steady_clock::now();
    ++m_recordedPrimitives;
    Command command;
    command.kind = Command::Kind::Submit;
    command.batch = batch;

    // [PROBE] TODO(remove) C-244：PS2X_GS_FSLAYER=1 时按帧聚合"带纹理图元的覆盖面积"，
    // 把单帧面积 ≥60% 屏幕的 (fbp,tbp,psm,tw,th,tbw) 组各打印一次（最多 40 组），
    // 用于枚举某个界面到底由哪些纹理层组成（全屏层常被拆成上百个三角形，逐条面积过滤会漏）。
    if (batch.state.prim.tme && batch.vertexCount > 0 && envFlag("PS2X_GS_FSLAYER"))
    {
        struct FsGroup
        {
            uint32_t fbp, tbp, psm, tw, th, tbw;
            uint32_t fst;
            double area;
            uint64_t n;
            unsigned aMin, aMax;
            // [PROBE] 归一化 UV 覆盖范围（0..1 为整张贴图），用来区分"整张铺满"与"只取子矩形"。
            float uMin, uMax, vMin, vMax;
        };
        static std::vector<FsGroup> s_frameGroups;
        static std::vector<FsGroup> s_seenGroups;
        static uint64_t s_frame = ~0ull;
        const uint64_t frame = GSCpuBackend::PresentCount();
        if (frame != s_frame)
        {
            // 结算上一帧：新出现的全屏层各打印一次。
            for (const FsGroup &g : s_frameGroups)
            {
                if (g.area < 640.0 * 448.0 * 0.6)
                    continue;
                bool seen = false;
                for (const FsGroup &s : s_seenGroups)
                {
                    if (s.fbp == g.fbp && s.tbp == g.tbp && s.psm == g.psm &&
                        s.tw == g.tw && s.th == g.th && s.tbw == g.tbw)
                    {
                        seen = true;
                        break;
                    }
                }
                if (seen || s_seenGroups.size() >= 40u)
                    continue;
                s_seenGroups.push_back(g);
                std::printf("[fslayer] #%zu f=%llu fbp=%u tbp=0x%04x psm=0x%02x tw=%u th=%u tbw=%u "
                            "area=%.0f n=%llu alpha=%u..%u fst=%u uv=%.3f..%.3f,%.3f..%.3f\n",
                            s_seenGroups.size() - 1u, (unsigned long long)s_frame,
                            g.fbp, g.tbp, g.psm, g.tw, g.th, g.tbw,
                            g.area, (unsigned long long)g.n, g.aMin, g.aMax, g.fst,
                            g.uMin, g.uMax, g.vMin, g.vMax);
                std::fflush(stdout);
            }
            s_frameGroups.clear();
            s_frame = frame;
        }
        float minX = batch.vertices[0].x, maxX = batch.vertices[0].x;
        float minY = batch.vertices[0].y, maxY = batch.vertices[0].y;
        unsigned aMin = 255u, aMax = 0u;
        // [PROBE] 归一化 UV（fst 用 texel/纹理宽，STQ 直接用 s/t）。
        const float twf = static_cast<float>(std::max<uint16_t>(batch.state.textureWidth, 1u));
        const float thf = static_cast<float>(std::max<uint16_t>(batch.state.textureHeight, 1u));
        const bool primFst = batch.state.prim.fst != 0u;
        float uMin = 1e9f, uMax = -1e9f, vMin = 1e9f, vMax = -1e9f;
        for (int i = 0; i < batch.vertexCount; ++i)
        {
            const GSVertex &v = batch.vertices[i];
            minX = std::min(minX, v.x);
            maxX = std::max(maxX, v.x);
            minY = std::min(minY, v.y);
            maxY = std::max(maxY, v.y);
            aMin = std::min(aMin, static_cast<unsigned>(v.a));
            aMax = std::max(aMax, static_cast<unsigned>(v.a));
            const float q = (std::fabs(v.q) > 1.0e-8f) ? std::fabs(v.q) : 1.0f;
            const float u01 = primFst ? (static_cast<float>(v.u >> 4) / twf) : (v.s / q);
            const float v01 = primFst ? (static_cast<float>(v.v >> 4) / thf) : (v.t / q);
            uMin = std::min(uMin, u01);
            uMax = std::max(uMax, u01);
            vMin = std::min(vMin, v01);
            vMax = std::max(vMax, v01);
        }
        const double area = static_cast<double>(std::max(0.0f, maxX - minX)) *
                            static_cast<double>(std::max(0.0f, maxY - minY));
        const auto &ctx = batch.state.context;
        const uint32_t fbp = ctx.frame.fbp;
        const uint32_t tbp = ctx.tex0.tbp0;
        const uint32_t psm = static_cast<uint32_t>(ctx.tex0.psm & 0x3Fu);
        const uint32_t tw = static_cast<uint32_t>(batch.state.textureWidth);
        const uint32_t th = static_cast<uint32_t>(batch.state.textureHeight);
        const uint32_t tbw = static_cast<uint32_t>(ctx.tex0.tbw);
        const uint32_t fst = batch.state.prim.fst != 0u ? 1u : 0u;
        FsGroup *hit = nullptr;
        for (FsGroup &g : s_frameGroups)
        {
            if (g.fbp == fbp && g.tbp == tbp && g.psm == psm &&
                g.tw == tw && g.th == th && g.tbw == tbw && g.fst == fst)
            {
                hit = &g;
                break;
            }
        }
        if (hit == nullptr)
        {
            FsGroup g{};
            g.fbp = fbp;
            g.tbp = tbp;
            g.psm = psm;
            g.tw = tw;
            g.th = th;
            g.tbw = tbw;
            g.fst = fst;
            g.aMin = 255u;
            g.aMax = 0u;
            g.uMin = 1e9f;
            g.uMax = -1e9f;
            g.vMin = 1e9f;
            g.vMax = -1e9f;
            s_frameGroups.push_back(g);
            hit = &s_frameGroups.back();
        }
        hit->area += area;
        ++hit->n;
        hit->aMin = std::min(hit->aMin, aMin);
        hit->aMax = std::max(hit->aMax, aMax);
        hit->uMin = std::min(hit->uMin, uMin);
        hit->uMax = std::max(hit->uMax, uMax);
        hit->vMin = std::min(hit->vMin, vMin);
        hit->vMax = std::max(hit->vMax, vMax);
        // [PROBE] PS2X_GS_FSDUMP=1：把"T8 512×512 整屏 + 低 alpha"这类淡入层图元的完整状态打出来
        //（tick/帧号/混色/测试/CLUT/TEX0 各字段），用于判断它到底该采样什么。只读，最多 60 条。
        {
            static const bool dumpEnabled = []
            {
                const char *value = std::getenv("PS2X_GS_FSDUMP");
                return value != nullptr && value[0] != '\0' && value[0] != '0';
            }();
            static uint64_t budget = 60u;
            static uint64_t lastFrame = ~0ull;
            static uint32_t perFrame = 0u;
            if (dumpEnabled && budget > 0u && psm == GS_PSM_T8 && tw == 512u && th == 512u &&
                area >= 640.0 * 448.0 * 0.6 && aMax <= 32u && batch.state.prim.tme)
            {
                if (frame != lastFrame)
                {
                    lastFrame = frame;
                    perFrame = 0u;
                }
                if (perFrame < 2u)
                {
                    ++perFrame;
                    --budget;
                    const GSVertex &v0 = batch.vertices[0];
                    std::printf("[fsd] tick=%llu f=%llu fbp=%u tbp=0x%04x tbw=%u tw=%u th=%u "
                                "alpha=%u..%u fst=%u abe=%u atst=0x%02x aref=%u "
                                "cbp=0x%04x cpsm=0x%02x csm=%u csa=%u tcc=%u tfx=%u "
                                "s/q=%.5f t/q=%.5f\n",
                                (unsigned long long)batch.tick, (unsigned long long)frame,
                                (unsigned)fbp, (unsigned)tbp, (unsigned)tbw,
                                (unsigned)tw, (unsigned)th, aMin, aMax, (unsigned)primFst,
                                (unsigned)batch.state.prim.abe, (unsigned)(ctx.test & 0xFFu),
                                (unsigned)((ctx.test >> 3) & 0xFFu),
                                (unsigned)ctx.tex0.cbp, (unsigned)ctx.tex0.cpsm,
                                (unsigned)ctx.tex0.csm, (unsigned)ctx.tex0.csa,
                                (unsigned)ctx.tex0.tcc, (unsigned)ctx.tex0.tfx,
                                (double)(v0.q != 0.0f ? v0.s / v0.q : 0.0),
                                (double)(v0.q != 0.0f ? v0.t / v0.q : 0.0));
                    std::fflush(stdout);
                }
            }
        }
    }

    // [PROBE] TODO(remove) C-252 诊断探针，默认关，结论落盘后删除。
    // 标题淡入层是"整屏 T8 512×512"（tbw=8、UV 0..1），但同一块 256KB 显存实际只被
    // dpsm=CT32/dbw=4/256×256 的上传写过（同页 CLUT 在 tbp+0x400），屏上因此呈 32 块拼贴。
    // 本探针一次判断"这块显存按哪种布局解码才是正确的那张图"：
    // PS2X_GS_TEXVAR=<起始帧号>（未设置或为 "0" 时不启用）命中首个整屏淡入层时，
    // 把同一块显存按 4 种布局各解码一张并导出 PNG 到 /tmp，只触发一次。只读，不改渲染路径。
#if !defined(PLATFORM_VITA)
    {
        static const bool s_texVarEnabled = []
        {
            const char *value = std::getenv("PS2X_GS_TEXVAR");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        static const uint64_t s_texVarStartFrame = []
        {
            const char *value = std::getenv("PS2X_GS_TEXVAR");
            return value != nullptr ? static_cast<uint64_t>(std::strtoull(value, nullptr, 0)) : 0ull;
        }();
        static bool s_texVarFired = false;
        if (s_texVarEnabled && !s_texVarFired && batch.state.prim.tme && batch.vertexCount > 0)
        {
            const uint64_t frame = GSCpuBackend::PresentCount();
            const GSContext &ctx = batch.state.context;
            const uint32_t psm = static_cast<uint32_t>(ctx.tex0.psm & 0x3Fu);
            const uint32_t tw = static_cast<uint32_t>(batch.state.textureWidth);
            const uint32_t th = static_cast<uint32_t>(batch.state.textureHeight);
            float minX = batch.vertices[0].x, maxX = minX;
            float minY = batch.vertices[0].y, maxY = minY;
            for (int i = 1; i < batch.vertexCount; ++i)
            {
                minX = std::min(minX, batch.vertices[i].x);
                maxX = std::max(maxX, batch.vertices[i].x);
                minY = std::min(minY, batch.vertices[i].y);
                maxY = std::max(maxY, batch.vertices[i].y);
            }
            const double area = static_cast<double>(std::max(0.0f, maxX - minX)) *
                                static_cast<double>(std::max(0.0f, maxY - minY));
            if (frame >= s_texVarStartFrame && psm == static_cast<uint32_t>(GS_PSM_T8) &&
                tw == 512u && th == 512u &&
                area >= 640.0 * 448.0 * 0.6)
            {
                s_texVarFired = true;
                std::printf("[texvar] fired f=%llu tick=%llu tbp=0x%04x cbp=0x%04x\n",
                            (unsigned long long)frame, (unsigned long long)batch.tick,
                            (unsigned)ctx.tex0.tbp0, (unsigned)ctx.tex0.cbp);
                std::fflush(stdout);
                // 同一块显存的 4 种解码布局：调色板布局（T8/T4）保留原 CLUT 字段，
                // 直接色布局（CT32/CT16）清空调色板字段。
                auto exportLayout = [&](const char *name, uint8_t layoutPsm, uint8_t layoutTbw,
                                        int w, int h, bool keepClut, const char *path)
                {
                    GSTex0Reg tex = ctx.tex0;
                    tex.psm = layoutPsm;
                    tex.tbw = layoutTbw;
                    if (!keepClut)
                    {
                        tex.cbp = 0u;
                        tex.cpsm = 0u;
                        tex.csm = 0u;
                        tex.csa = 0u;
                    }
                    uint64_t key = 0u;
                    std::shared_ptr<const std::vector<uint8_t>> pixels;
                    uint32_t outWidth = 0u;
                    uint32_t outHeight = 0u;
                    if (!SnapshotTexture(ctx, tex, batch.state.texa, w, h, key, pixels, outWidth, outHeight) ||
                        pixels == nullptr || pixels->empty())
                    {
                        std::printf("[texvar] skip %s\n", name);
                        std::fflush(stdout);
                        return;
                    }
                    // SnapshotTexture 输出 RGBA8888、行优先、y=0 在顶部，
                    // 与 PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 一致（照抄进程内其它 ExportImage 写法）。
                    Image image{};
                    image.data = const_cast<uint8_t *>(pixels->data());
                    image.width = static_cast<int>(outWidth);
                    image.height = static_cast<int>(outHeight);
                    image.mipmaps = 1;
                    image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                    ExportImage(image, path);
                };
                exportLayout("t8_512x512", static_cast<uint8_t>(GS_PSM_T8), 8u, 512, 512, true,
                             "/tmp/ps2x_texvar_1_t8_512x512.png");
                exportLayout("ct32_256x256", static_cast<uint8_t>(GS_PSM_CT32), 4u, 256, 256, false,
                             "/tmp/ps2x_texvar_2_ct32_256x256.png");
                exportLayout("ct16_512x256", static_cast<uint8_t>(GS_PSM_CT16), 8u, 512, 256, false,
                             "/tmp/ps2x_texvar_3_ct16_512x256.png");
                exportLayout("t4_1024x512", static_cast<uint8_t>(GS_PSM_T4), 16u, 1024, 512, true,
                             "/tmp/ps2x_texvar_4_t4_1024x512.png");
                // C-253：T8 解码图里"FES"等元素内部清晰、块间错位 ⇒ 先排除页排列(tbw)口径差异。
                exportLayout("t8_tbw4_512x512", static_cast<uint8_t>(GS_PSM_T8), 4u, 512, 512, true,
                             "/tmp/ps2x_texvar_5_t8_tbw4_512x512.png");
                exportLayout("t8_tbw16_512x512", static_cast<uint8_t>(GS_PSM_T8), 16u, 512, 512, true,
                             "/tmp/ps2x_texvar_6_t8_tbw16_512x512.png");
                // C-253：同时导出该图元实际使用的 256 色调色板(16×16 CT32)，判断它是"图像调色板"还是"渐变/抖动表"。
                {
                    GSTex0Reg clut = ctx.tex0;
                    clut.psm = static_cast<uint8_t>(GS_PSM_CT32);
                    clut.tbw = 1u;
                    clut.tbp0 = ctx.tex0.cbp;
                    clut.cbp = 0u;
                    clut.cpsm = 0u;
                    clut.csm = 0u;
                    clut.csa = 0u;
                    uint64_t key = 0u;
                    std::shared_ptr<const std::vector<uint8_t>> pixels;
                    uint32_t outWidth = 0u;
                    uint32_t outHeight = 0u;
                    if (SnapshotTexture(ctx, clut, batch.state.texa, 16, 16, key, pixels, outWidth, outHeight) &&
                        pixels != nullptr && !pixels->empty())
                    {
                        Image image{};
                        image.data = const_cast<uint8_t *>(pixels->data());
                        image.width = static_cast<int>(outWidth);
                        image.height = static_cast<int>(outHeight);
                        image.mipmaps = 1;
                        image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                        ExportImage(image, "/tmp/ps2x_texvar_7_clut_16x16.png");
                    }
                    else
                    {
                        std::printf("[texvar] skip clut_16x16\n");
                        std::fflush(stdout);
                    }
                }
            }
        }
    }
#endif

    // [PROBE] TODO(remove) C-266：对每个首次出现的整屏 T8 512×512 图元，按运行时真实路径
    // 解码该纹理并导出 PNG（第一张 tbp 各一次，最多 16 张），用来确认"解码结果=云图还是拼贴"。
    // PS2X_GS_T8DUMP=<起始帧> 启用；只读，不改渲染。
#if !defined(PLATFORM_VITA)
    {
        static const bool s_t8DumpEnabled = []
        {
            const char *value = std::getenv("PS2X_GS_T8DUMP");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        static const uint64_t s_t8DumpStart = []
        {
            const char *value = std::getenv("PS2X_GS_T8DUMP");
            return value != nullptr ? static_cast<uint64_t>(std::strtoull(value, nullptr, 0)) : 0ull;
        }();
        static std::vector<uint32_t> s_t8DumpDone;
        if (s_t8DumpEnabled && batch.state.prim.tme && batch.vertexCount > 0 &&
            s_t8DumpDone.size() < 16u)
        {
            const uint64_t frame = GSCpuBackend::PresentCount();
            const GSContext &ctx = batch.state.context;
            const uint32_t psm = static_cast<uint32_t>(ctx.tex0.psm & 0x3Fu);
            const uint32_t tw = static_cast<uint32_t>(batch.state.textureWidth);
            const uint32_t th = static_cast<uint32_t>(batch.state.textureHeight);
            float minX = batch.vertices[0].x, maxX = minX;
            float minY = batch.vertices[0].y, maxY = minY;
            for (int i = 1; i < batch.vertexCount; ++i)
            {
                minX = std::min(minX, batch.vertices[i].x);
                maxX = std::max(maxX, batch.vertices[i].x);
                minY = std::min(minY, batch.vertices[i].y);
                maxY = std::max(maxY, batch.vertices[i].y);
            }
            const double area = static_cast<double>(std::max(0.0f, maxX - minX)) *
                                static_cast<double>(std::max(0.0f, maxY - minY));
            const uint32_t tbp = static_cast<uint32_t>(ctx.tex0.tbp0);
            bool done = false;
            for (uint32_t v : s_t8DumpDone)
                done = done || (v == tbp);
            if (frame >= s_t8DumpStart && psm == static_cast<uint32_t>(GS_PSM_T8) &&
                tw == 512u && th == 512u && area >= 640.0 * 448.0 * 0.6 && !done)
            {
                s_t8DumpDone.push_back(tbp);
                uint64_t key = 0u;
                std::shared_ptr<const std::vector<uint8_t>> pixels;
                uint32_t outWidth = 0u;
                uint32_t outHeight = 0u;
                if (SnapshotTexture(ctx, ctx.tex0, batch.state.texa, 512, 512, key, pixels,
                                    outWidth, outHeight) &&
                    pixels != nullptr && !pixels->empty())
                {
                    const std::string path = "/tmp/ps2x_t8dump_tbp" + std::to_string(tbp) +
                                             "_f" + std::to_string(frame) + ".png";
                    Image image{};
                    image.data = const_cast<uint8_t *>(pixels->data());
                    image.width = static_cast<int>(outWidth);
                    image.height = static_cast<int>(outHeight);
                    image.mipmaps = 1;
                    image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                    ExportImage(image, path.c_str());
                    std::printf("[t8dump] f=%llu tbp=0x%04x cbp=0x%04x -> %s\n",
                                (unsigned long long)frame, (unsigned)tbp,
                                (unsigned)ctx.tex0.cbp, path.c_str());
                    std::fflush(stdout);
                    // 同时存该 tbp 的 256KB 显存原文 + 1KB CLUT 显存原文，便于离线比对“显存里到底是什么”。
                    {
                        const uint32_t base = (tbp << 8u) & 0x3FFFFFu;
                        const std::string rawPath = "/tmp/ps2x_t8raw_tbp" + std::to_string(tbp) +
                                                    "_f" + std::to_string(frame) + ".bin";
                        FILE *rawFile = std::fopen(rawPath.c_str(), "wb");
                        if (rawFile != nullptr)
                        {
                            const uint32_t remain = (m_vramSize > base) ? (m_vramSize - base) : 0u;
                            std::fwrite(m_vram + base, 1u, std::min<uint32_t>(262144u, remain), rawFile);
                            std::fclose(rawFile);
                        }
                        const uint32_t clutBase = (static_cast<uint32_t>(ctx.tex0.cbp) << 8u) & 0x3FFFFFu;
                        const std::string clutPath = "/tmp/ps2x_t8clut_tbp" + std::to_string(tbp) +
                                                     "_f" + std::to_string(frame) + ".bin";
                        FILE *clutFile = std::fopen(clutPath.c_str(), "wb");
                        if (clutFile != nullptr)
                        {
                            const uint32_t remain = (m_vramSize > clutBase) ? (m_vramSize - clutBase) : 0u;
                            std::fwrite(m_vram + clutBase, 1u, std::min<uint32_t>(1024u, remain), clutFile);
                            std::fclose(clutFile);
                        }
                    }
                }
                else
                {
                    std::printf("[t8dump] f=%llu tbp=0x%04x snapshot failed\n",
                                (unsigned long long)frame, (unsigned)tbp);
                    std::fflush(stdout);
                }
            }
        }
    }
#endif

    // 纹理快照必须在 CPU 光栅化之前取：那正是 CPU 采样纹理的时刻。
    // （反馈效果里纹理与帧缓冲重叠，绘制后的内容已经包含这一笔，不能用。）
    if (batch.state.prim.tme)
    {
        uint64_t key = 0u;
        std::shared_ptr<const std::vector<uint8_t>> pixels;
        uint32_t texWidth = 0u;
        uint32_t texHeight = 0u;
        // [EXPERIMENT] C-241/C-243：命中 TEXFORCE 的 tbp 且提交格式为 T8 时，
        // 按"上传时的真实写入布局"（CT32/tbw=4/256×256）解码。
        // T4 1024×512 等其它格式在同一 tbp 上是合法的独立图层（汉化组 logo），不能改。
        GSTex0Reg tex0 = batch.state.context.tex0;
        int texW = static_cast<int>(batch.state.textureWidth);
        int texH = static_cast<int>(batch.state.textureHeight);
        const uint32_t forceTbp = texForceCt32Tbp();
        const bool forceAuto = forceTbp == 0xFFFFFFFEu;
        const bool forceHit = forceAuto
            ? (static_cast<uint8_t>(tex0.psm & 0x3Fu) == GS_PSM_T8 &&
               batch.state.textureWidth == 512u && batch.state.textureHeight == 512u)
            : (forceTbp != 0xFFFFFFFFu && tex0.tbp0 == forceTbp);
        if (forceHit)
        {
            const uint8_t srcPsm = static_cast<uint8_t>(tex0.psm & 0x3Fu);
            static uint64_t s_nT8 = 0u;
            static uint64_t s_nT4 = 0u;
            static uint64_t s_nOther = 0u;
            static bool s_firstT8 = false;
            static bool s_firstT4 = false;
            static bool s_firstOther = false;
            if (srcPsm == GS_PSM_T8)
            {
                if (!s_firstT8)
                {
                    s_firstT8 = true;
                    std::printf("[texforce] first T8 tbp=0x%04x tbw=%u tw/th=%u/%u -> CT32 256x256\n",
                                (unsigned)tex0.tbp0, (unsigned)tex0.tbw,
                                (unsigned)batch.state.textureWidth, (unsigned)batch.state.textureHeight);
                    std::fflush(stdout);
                }
                ++s_nT8;
                tex0.psm = GS_PSM_CT32;
                tex0.tbw = 4u;
                texW = 256;
                texH = 256;
            }
            else if (srcPsm == GS_PSM_T4)
            {
                if (!s_firstT4)
                {
                    s_firstT4 = true;
                    std::printf("[texforce] first T4 tbp=0x%04x tbw=%u tw/th=%u/%u (保持原解码)\n",
                                (unsigned)tex0.tbp0, (unsigned)tex0.tbw,
                                (unsigned)batch.state.textureWidth, (unsigned)batch.state.textureHeight);
                    std::fflush(stdout);
                }
                ++s_nT4;
            }
            else
            {
                if (!s_firstOther)
                {
                    s_firstOther = true;
                    std::printf("[texforce] first other psm=0x%02x tbp=0x%04x tbw=%u tw/th=%u/%u (保持原解码)\n",
                                (unsigned)srcPsm, (unsigned)tex0.tbp0, (unsigned)tex0.tbw,
                                (unsigned)batch.state.textureWidth, (unsigned)batch.state.textureHeight);
                    std::fflush(stdout);
                }
                ++s_nOther;
            }
            const uint64_t statTotal = s_nT8 + s_nT4 + s_nOther;
            if ((statTotal % 600u) == 0u)
            {
                std::printf("[texforce] stat n=%llu t8=%llu t4=%llu other=%llu\n",
                            (unsigned long long)statTotal, (unsigned long long)s_nT8,
                            (unsigned long long)s_nT4, (unsigned long long)s_nOther);
                std::fflush(stdout);
            }
        }
        if (SnapshotTexture(batch.state.context, tex0, batch.state.texa,
                            texW, texH,
                            key, pixels, texWidth, texHeight))
        {
            command.hasTexture = true;
            command.textureKey = key;
            command.texturePixels = std::move(pixels);
            command.textureWidth = texWidth;
            command.textureHeight = texHeight;
            command.textureLinear = batch.state.linearFilter;
            command.texturePsm = static_cast<uint8_t>(tex0.psm & 0x3Fu);
            command.textureCbp = batch.state.context.tex0.cbp;
            command.textureCpsm = batch.state.context.tex0.cpsm;
            command.textureCsm = batch.state.context.tex0.csm;
            command.textureCsa = batch.state.context.tex0.csa;
        }
    }

    // CPU 参考后端只在开启对拍时完整光栅化；平时 GL 是唯一的光栅化者。
    if (m_cpuReference)
        m_cpu->Submit(batch);

    Enqueue(std::move(command));
    g_eeSubmitNs.fetch_add(static_cast<uint64_t>(
                               std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - submitStart)
                                   .count()),
                           std::memory_order_relaxed);
}

void GSGpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    // CLUT 只影响 CPU 侧的解码缓存（调色板展开）；GL 线程不消费这条命令，
    // 入队只会白占队列槽位，3D 场景里每秒几十上百条就是纯浪费。
    m_cpu->LoadClut(tex0, texclut);
}

void GSGpuBackend::Enqueue(Command &&command)
{
    std::lock_guard<std::mutex> lock(m_queueMutex);
    // 纹理快照是 shared_ptr：同一帧里几千条 Submit 引用同一张纹理时只能计一次，
    // 否则 512²(1MB) 纹理在第 256 条就撞上 256MB 上限，整队被清空。
    uint64_t textureBytes = 0u;
    if (command.texturePixels && m_countedTextures.insert(command.texturePixels.get()).second)
        textureBytes = static_cast<uint64_t>(command.texturePixels->size());
    const uint64_t cost = static_cast<uint64_t>(command.region.rgba.size()) + textureBytes;
    // 命令数或携带的数据量任一超限都整体丢弃：渲染线程已经明显落后，
    // 继续堆积只会把内存吃光（纹理/区域快照是 MB 级的）。
    if (m_queue.size() >= kMaxQueuedCommands ||
        (cost != 0u && m_queuedBytes + cost > (256ull << 20)))
    {
        if (m_queue.size() >= kMaxQueuedCommands)
            ++m_droppedByCount;
        else
            ++m_droppedByBytes;
        m_queue.clear();
        m_queuedBytes = 0u;
        m_countedTextures.clear();
        m_frameDropped = true;
        ++m_droppedFrames;
        // Present 本身如果撞上溢出，之前画的东西也已经丢了，必须标记为不完整。
        if (command.kind == Command::Kind::Present)
            command.presentIncomplete = true;
    }
    m_queuedBytes += cost;
    m_queue.push_back(std::move(command));
    m_peakQueueDepth = std::max(m_peakQueueDepth, m_queue.size());
    m_peakQueuedBytes = std::max(m_peakQueuedBytes, m_queuedBytes);
}

uint32_t GSGpuBackend::ExecutePendingCommands()
{
    // [who] 统计 GL 线程执行命令的耗时（含提前 return 的路径）。
    struct ScopedExecTimer
    {
        std::chrono::steady_clock::time_point start{std::chrono::steady_clock::now()};
        ~ScopedExecTimer()
        {
            g_glExecuteNs.fetch_add(static_cast<uint64_t>(
                                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - start)
                                            .count()),
                                    std::memory_order_relaxed);
        }
    } scopedExecTimer;
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_renderQueue.swap(m_queue);
        m_queuedBytes = 0u;
        m_countedTextures.clear();
    }
    if (m_renderQueue.empty())
        return 0u;

    const uint32_t count = static_cast<uint32_t>(m_renderQueue.size());

#if !defined(PLATFORM_VITA)
    if (m_gl == nullptr)
    {
        m_gl = std::make_unique<GsGlRenderer>();
        m_gl->cpu = m_cpu.get();
        m_gl->vram = m_vram;
        m_gl->vramSize = m_vramSize;
    }
    if (m_gl->init())
    {
        // [PROBE] 重帧（3D 场景图元数远高于界面帧）每 2 秒抽一帧，打印前 24 条图元的顶点细节。
        // 界面帧只有几千图元/秒，3D 帧是几万，用这个阈值可以自动抓到 3D 帧。
        {
            size_t submits = 0u;
            for (const auto &command : m_renderQueue)
                submits += (command.kind == Command::Kind::Submit) ? 1u : 0u;
            static uint64_t s_lastSpikeMs = 0u;
            const uint64_t spikeNow = static_cast<uint64_t>(GetTime() * 1000.0);
            if (submits >= 400u && spikeNow - s_lastSpikeMs >= 2000u)
            {
                s_lastSpikeMs = spikeNow;
                m_gl->primSpikeBudget = 24;
                RUNTIME_LOG("[gpu:spike] submits=" << submits << std::endl);
            }
        }
        for (auto &command : m_renderQueue)
        {
            switch (command.kind)
            {
            case Command::Kind::Submit:
                if (m_gl->dumpPng && (!m_gl->hasTick || command.batch.tick != m_gl->currentTick))
                {
                    m_gl->flushTick();
                    m_gl->currentTick = command.batch.tick;
                    m_gl->hasTick = true;
                }
                m_gl->drawPrimitive(command.batch, command);
                break;
            case Command::Kind::UploadRegion:
                m_gl->uploadRegion(command.region);
                break;
            case Command::Kind::ClearFramebuffer:
                m_gl->clearTarget(command.context, command.clearColor);
                break;
            case Command::Kind::LoadClut:
                // CLUT 由 CPU 后端的解码缓存负责，GPU 侧无需单独处理。
                break;
            case Command::Kind::Present:
                // 必须当场上屏/dump：一次 ExecutePendingCommands 可能吞掉好几个 tick 的命令，
                // 放到循环结束后再读，FBO 已经推进到更晚的画面了。
                m_gl->endCommands();
                m_gl->presentTarget(command);
                break;
            }
        }
        m_gl->endCommands();

        static uint64_t s_lastReport = 0u;
        static uint64_t s_lastDrawn = 0u;
        static uint64_t s_lastPresents = 0u;
        static uint64_t s_lastEeNs = 0u;
        static uint64_t s_lastGlNs = 0u;
        static uint64_t s_lastRecorded = 0u;
        const uint64_t now = static_cast<uint64_t>(GetTime() * 1000.0);
        if (now - s_lastReport >= 2000u)
        {
            s_lastReport = now;
            // rec/s 是 GS 前端送进后端的图元速率（与后端无关），drawn/s 是真正落到 GL 的速率。
            // 3D 场景里 rec/s 很小说明几何根本没到 GS（VU1/VIF1 侧），不是渲染问题。
            const uint64_t drawn = m_gl->drawnPrimitives;
            const uint64_t recorded = m_recordedPrimitives;
            // 队列峰值与丢弃原因：区分"条数先到"还是"字节先到"，是判断要不要合批的依据。
            size_t peakDepth = 0u;
            uint64_t peakBytes = 0u;
            uint64_t dropByCount = 0u;
            uint64_t dropByBytes = 0u;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                peakDepth = m_peakQueueDepth;
                peakBytes = m_peakQueuedBytes;
                dropByCount = m_droppedByCount;
                dropByBytes = m_droppedByBytes;
                m_peakQueueDepth = 0u;
                m_peakQueuedBytes = 0u;
                m_droppedByCount = 0u;
                m_droppedByBytes = 0u;
            }
            RUNTIME_LOG("[gpu:gl] rec/s=" << (recorded - s_lastRecorded)
                                          << " drawn/s=" << (drawn - s_lastDrawn)
                                          << " drawn=" << drawn
                                          << " qPeak=" << peakDepth
                                          << " qPeakMB=" << (peakBytes >> 20)
                                          << " dropN=" << dropByCount
                                          << " dropB=" << dropByBytes
                                          << " texUpload=" << m_gl->textureUploads
                                          << " flip/s=" << (m_gl->presents - s_lastPresents)
                                          << " eeMs=" << ((g_eeSubmitNs.load() - s_lastEeNs) / 1000000ull)
                                          << " glMs=" << ((g_glExecuteNs.load() - s_lastGlNs) / 1000000ull)
                                          << " fbUpload=" << m_gl->targetUploads
                                          << " clears=" << m_gl->clearCount
                                          << " skipTex=" << m_gl->skippedTexture
                                          << " skipPrim=" << m_gl->skippedPrimitive
                                          << " skipZ=" << m_gl->skippedZtest
                                          << " skipDate=" << m_gl->skippedDate
                                          << " skipMask=" << m_gl->skippedFbmsk
                                          << " skipPabe=" << m_gl->skippedPabe
                                          << " skipPsm=" << m_gl->skippedFramePsm
                                          << " skipAtest=" << m_gl->skippedAlphaTest
                                          << " skipBlend=" << m_gl->skippedBlend
                                          << " skipTarget=" << m_gl->skippedTarget
                                          << " present=" << m_gl->presentDumps
                                          << " dumps=" << m_gl->dumpedTicks
                                          << " drops=" << m_droppedFrames
                                          << std::endl);
            s_lastDrawn = drawn;
            s_lastPresents = m_gl->presents;
            s_lastEeNs = g_eeSubmitNs.load();
            s_lastGlNs = g_glExecuteNs.load();
            s_lastRecorded = recorded;

            static uint64_t s_lastSkips[6] = {};
            const uint64_t skips[6] = {m_gl->skippedPrimitive, m_gl->skippedZtest,
                                       m_gl->skippedTexture, m_gl->skippedAlphaTest,
                                       m_gl->skippedTarget, m_gl->skippedFramePsm};
            RUNTIME_LOG("[gpu:skips] prim=" << (skips[0] - s_lastSkips[0])
                                            << " z=" << (skips[1] - s_lastSkips[1])
                                            << " tex=" << (skips[2] - s_lastSkips[2])
                                            << " atest=" << (skips[3] - s_lastSkips[3])
                                            << " target=" << (skips[4] - s_lastSkips[4])
                                            << " psm=" << (skips[5] - s_lastSkips[5])
                                            << std::endl);
            for (int i = 0; i < 6; ++i)
                s_lastSkips[i] = skips[i];
        }
    }
#endif

    m_renderQueue.clear();
    m_executedCommands += count;
    return count;
}

bool GSGpuBackend::TakePresentedTexture(GsGpuPresentView &out)
{
#if !defined(PLATFORM_VITA)
    if (m_gl != nullptr)
        return m_gl->takePresentedTexture(out);
#endif
    return false;
}

void GSGpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    // direction 0=host→local，2=local→local；1（local→host）不写 VRAM。
    m_transfer = command;
    m_transferActive = (command.direction == 0u);
    m_cpu->BeginTransfer(command);

    // local→local 在 CPU 后端里是同步完成的：此刻 VRAM 已经是最终内容，
    // 直接把目标区域快照入队（视频/整屏 blit/记忆卡蓝图都走这条路径）。
    if (command.direction == 2u &&
        command.trxreg.rrw != 0u && command.trxreg.rrh != 0u)
    {
        const int w = static_cast<int>(command.trxreg.rrw);
        const int h = static_cast<int>(command.trxreg.rrh);
        const bool createTarget = (w >= 256 && h >= 128);
        QueueRegionUpload(command.bitbltbuf.dbp, command.bitbltbuf.dbw, command.bitbltbuf.dpsm,
                          static_cast<int>(command.trxpos.dsax),
                          static_cast<int>(command.trxpos.dsay), w, h, createTarget);
    }
}

void GSGpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    m_cpu->UploadImage(data, sizeBytes);

    // host→local 可能分多个 GIF 包上传：CPU 后端收满整个区域后 direction 会变成 3。
    // 只有在收满的那一刻才把目标区域快照入队，避免把未写完的半截数据当成权威内容。
    if (m_transferActive)
    {
        const GSTransferSnapshot state = m_cpu->GetTransferSnapshot();
        if (state.direction == 3u)
        {
            m_transferActive = false;
            const int w = static_cast<int>(m_transfer.trxreg.rrw);
            const int h = static_cast<int>(m_transfer.trxreg.rrh);
            const bool createTarget = (w >= 256 && h >= 128);
            QueueRegionUpload(m_transfer.bitbltbuf.dbp, m_transfer.bitbltbuf.dbw, m_transfer.bitbltbuf.dpsm,
                              static_cast<int>(m_transfer.trxpos.dsax),
                              static_cast<int>(m_transfer.trxpos.dsay), w, h, createTarget);
        }
    }
}

void GSGpuBackend::Flush()
{
    m_cpu->Flush();
}

void GSGpuBackend::TextureFlush()
{
    m_cpu->TextureFlush();
}

void GSGpuBackend::Sync(GSSyncReason reason)
{
    m_cpu->Sync(reason);
}

PresentationFrame GSGpuBackend::Present(const GSPresentationRequest &request)
{
    // [PROBE] PS2X_GS_VRAMDUMP_EVERY=<n>：每 n 帧导出一次 4MB VRAM 到
    // /tmp/ps2x_vram_<frame>.bin（最多 8 份），用于离线对比同一区块在
    // 不同 PSM 下的解码结果。
    static const uint32_t s_vramDumpEvery = []
    {
        const char *value = std::getenv("PS2X_GS_VRAMDUMP_EVERY");
        return (value != nullptr && value[0] != '\0') ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u;
    }();
    static uint32_t s_vramDumpCount = 0u;
    static uint64_t s_vramDumpFrame = 0u;
    const uint64_t vramDumpFrameIndex = s_vramDumpFrame++;
    if (s_vramDumpEvery != 0u && (vramDumpFrameIndex % s_vramDumpEvery) == 0u && s_vramDumpCount < 8u)
    {
        std::vector<uint8_t> vram;
        m_cpu->SnapshotVram(vram);
        const std::string path = "/tmp/ps2x_vram_" + std::to_string(vramDumpFrameIndex) + ".bin";
        if (FILE *file = std::fopen(path.c_str(), "wb"))
        {
            std::fwrite(vram.data(), 1u, vram.size(), file);
            std::fclose(file);
            ++s_vramDumpCount;
            RUNTIME_LOG("[vramdump] frame=" << vramDumpFrameIndex << " bytes=" << vram.size() << " path=" << path << std::endl);
        }
    }

    // CPU 后端仍是"参考帧"和游戏逻辑的驱动；GL 画面是独立渲染出来的权威上屏来源。
    PresentationFrame frame = m_cpu->Present(request);
    if (frame.width == 0u || frame.height == 0u)
        return frame;

    static const bool s_dumpPresent = envFlag("PS2X_GS_GPU_PRESENT");
    static const bool s_displayPresent = envFlag("PS2X_GS_GPU_DISPLAY");
    Command command;
    command.kind = Command::Kind::Present;
    command.presentFbp = frame.sourceFbp;
    command.presentFrame = frame.sourceFrame;
    command.presentOriginX = frame.sourceOriginX;
    command.presentOriginY = frame.sourceOriginY;
    command.presentWidth = frame.width;
    command.presentHeight = frame.height;
    command.presentTick = request.vsyncTick;

    // 宿主线程的 Present 时刻与 GS 命令流无关：在这里入队，渲染线程取景时缓冲
    // 可能正被画到一半（整屏闪 / 两个三角形各自闪）。所以只记下"该显示哪块缓冲"，
    // 等游戏线程翻页时再入队（OnFrameFlip）。
    bool enqueueNow = false;
    {
        std::lock_guard<std::mutex> lock(m_flipMutex);
        m_cachedPresent = command;
        m_hasCachedPresent = true;
        // 只要翻页路径已经上过屏，宿主路径就不再入队：两条路径的取景时刻不同，
        // 同时存在会让窗口在"新帧/旧帧"之间交替（60Hz 闪烁）。
        // 启动最初几场还没翻过页，才由宿主路径保证画面能出来。
        enqueueNow = (m_flipSerial == 0u);
    }
    if (!enqueueNow)
        return frame;

    command.presentIncomplete = m_frameDropped;
    m_frameDropped = false;
    if (s_dumpPresent || s_displayPresent)
    {
        // CPU 成品帧只在 dump 对拍时才需要，正常上屏时不要每帧复制 1MB+。
        if (s_dumpPresent)
            command.presentCpuPixels = frame.pixels;
#if !defined(PLATFORM_VITA)
        // 只用于"GL 完全没有这个显示源"时兜底建 target；
        // 有 GL target 时 presentTarget 不会用它覆盖 GL 渲染结果。
        GSFrameReg sourceFrame = frame.sourceFrame;
        decodeFrameFromVram(m_vram, m_vramSize, sourceFrame,
                            static_cast<int>(frame.sourceOriginX),
                            static_cast<int>(frame.sourceOriginY),
                            static_cast<int>(frame.width),
                            static_cast<int>(frame.height),
                            command.presentSourcePixels);
#endif
    }
    Enqueue(std::move(command));
    return frame;
}

void GSGpuBackend::OnFrameFlip(uint64_t vsyncTick)
{
#if !defined(PLATFORM_VITA)
    // [flip-dbg] 翻页到上屏之间的漏斗：调用 / 同场去重 / 无缓存 / 真正入队。
    static std::atomic<uint64_t> s_flipCalls{0u};
    static std::atomic<uint64_t> s_flipTickSkip{0u};
    static std::atomic<uint64_t> s_flipNoCache{0u};
    static std::atomic<uint64_t> s_flipEnqueued{0u};
    static std::atomic<int64_t> s_flipLastReportNs{0};
    ++s_flipCalls;
    const int64_t flipNowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
    struct FlipReport
    {
        uint64_t calls, tickSkips, noCache, enqueued;
    };
    auto reportFlip = [&](const char *tag) -> FlipReport
    {
        FlipReport r{s_flipCalls.load(), s_flipTickSkip.load(), s_flipNoCache.load(),
                     s_flipEnqueued.load()};
        int64_t last = s_flipLastReportNs.load(std::memory_order_relaxed);
        if (last == 0)
        {
            s_flipLastReportNs.store(flipNowNs, std::memory_order_relaxed);
        }
        else if (flipNowNs - last >= 2000000000LL &&
                 s_flipLastReportNs.compare_exchange_strong(last, flipNowNs))
        {
            static uint64_t s_prev[4] = {0u, 0u, 0u, 0u};
            static uint64_t s_prevTick = 0u;
            const uint64_t tickNow = vsyncTick;
            const uint64_t tickDelta = (s_prevTick == 0u) ? 0u : (tickNow - s_prevTick);
            s_prevTick = tickNow;
            std::fprintf(stderr, "[flipdbg] %s tick=+%llu calls=+%llu tickSkip=+%llu noCache=+%llu enq=+%llu\n",
                         tag,
                         (unsigned long long)tickDelta,
                         (unsigned long long)(r.calls - s_prev[0]),
                         (unsigned long long)(r.tickSkips - s_prev[1]),
                         (unsigned long long)(r.noCache - s_prev[2]),
                         (unsigned long long)(r.enqueued - s_prev[3]));
            std::fflush(stderr);
            s_prev[0] = r.calls; s_prev[1] = r.tickSkips; s_prev[2] = r.noCache; s_prev[3] = r.enqueued;
        }
        return r;
    };
    Command command;
    {
        std::lock_guard<std::mutex> lock(m_flipMutex);
        // 还没经过一次 Present（启动最初几场）时交给宿主路径，保证首帧能上屏。
        if (!m_hasCachedPresent)
        {
            ++s_flipNoCache;
            reportFlip("skip");
            return;
        }
        // 实测：每场会写两个 FRAME 寄存器（各触发一次翻页），其中第二次翻页时
        // 显示缓冲已被清空/重画（采样全黑）。只有本场第一次翻页才是帧边界。
        if (vsyncTick == m_lastFlipTick)
        {
            ++s_flipTickSkip;
            reportFlip("skip");
            return;
        }
        m_lastFlipTick = vsyncTick;
        command = m_cachedPresent;
        ++m_flipSerial;
    }
    command.presentTick = vsyncTick;
    command.presentIncomplete = m_frameDropped;
    m_frameDropped = false;
    Enqueue(std::move(command));
    ++s_flipEnqueued;
    reportFlip("ok");
#else
    (void)vsyncTick;
#endif
}

bool GSGpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    Command command;
    command.kind = Command::Kind::ClearFramebuffer;
    command.context = context;
    command.clearColor = rgba;
    Enqueue(std::move(command));
    static const bool s_logClear = envFlag("PS2X_GS_GPU_PRIMLOG");
    if (s_logClear)
    {
        RUNTIME_LOG("[gpu:clear] fbp=" << context.frame.fbp
                                       << " fbw=" << context.frame.fbw
                                       << " psm=" << static_cast<unsigned>(context.frame.psm)
                                       << " fbmsk=0x" << std::hex << context.frame.fbmsk << std::dec
                                       << " rgba=0x" << std::hex << rgba << std::dec
                                       << " scissor=" << context.scissor.x0 << "," << context.scissor.y0
                                       << "-" << context.scissor.x1 << "," << context.scissor.y1
                                       << std::endl);
    }
    return m_cpu->ClearFramebuffer(context, rgba);
}

uint32_t GSGpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    return m_cpu->ConsumeLocalToHostBytes(dst, maxBytes);
}

uint32_t GSGpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    return m_cpu->ReadVram(psm, base, bw, x, y);
}

void GSGpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    m_cpu->WriteVram(psm, base, bw, x, y, value);
}

void GSGpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    m_cpu->SnapshotVram(out);
}

GSTransferSnapshot GSGpuBackend::GetTransferSnapshot() const
{
    return m_cpu->GetTransferSnapshot();
}

std::unique_ptr<GSRasterBackend> CreateGsRasterBackend()
{
    const char *value = std::getenv("PS2X_GS_BACKEND");
    const std::string mode = (value != nullptr && value[0] != '\0') ? value : "cpu";

    bool wantGl = false;
    if (mode == "gl" || mode == "gpu")
        wantGl = true;
    else if (mode == "auto")
#if defined(PLATFORM_VITA)
        wantGl = false; // Vita 上 GL 路径只是冒烟目标，默认仍用软光栅
#else
        wantGl = true;
#endif

    std::unique_ptr<GSRasterBackend> backend =
        wantGl ? std::unique_ptr<GSRasterBackend>(std::make_unique<GSGpuBackend>())
               : std::unique_ptr<GSRasterBackend>(std::make_unique<GSCpuBackend>());

    const GsBackendCapabilities caps = backend->Capabilities();
    RUNTIME_LOG("[gs] backend=" << caps.name << " (PS2X_GS_BACKEND=" << mode << ")"
                                << " depthTest=" << (caps.depthTest ? 1 : 0)
                                << " directPresent=" << (caps.directPresent ? 1 : 0) << std::endl);
    // C-214：启动时打印实验开关的实际取值，堵住“环境变量没传进进程 → 白跑一轮”。
    {
        auto envFlag = [](const char *name)
        {
            const char *v = std::getenv(name);
            return (v != nullptr && v[0] == '1') ? 1 : 0;
        };
        RUNTIME_LOG("[gs] switches: FLUSHALWAYS=" << envFlag("PS2X_GS_FLUSHALWAYS")
                    << " FB_TEX_INVALIDATE=" << envFlag("PS2X_GS_FB_TEX_INVALIDATE")
                    << " TEXCACHE=" << envFlag("PS2X_TEXCACHE")
                    << " TEXDECODE=" << envFlag("PS2X_TEXDECODE")
                    << " UPBUF=" << envFlag("PS2X_GS_UPBUF") << std::endl);
    }
    return backend;
}

uint32_t ExecuteGsGpuPendingCommands()
{
    GSGpuBackend *backend = g_activeGpuBackend.load(std::memory_order_acquire);
    return (backend != nullptr) ? backend->ExecutePendingCommands() : 0u;
}

bool CopyGsGpuPresentedTexture(GsGpuPresentView &out)
{
    GSGpuBackend *backend = g_activeGpuBackend.load(std::memory_order_acquire);
    return (backend != nullptr) ? backend->TakePresentedTexture(out) : false;
}
