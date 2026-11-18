#include "runtime/gs/gs_gpu_backend.h"

#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "ps2_log.h"

#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if !defined(PLATFORM_VITA)
#include "raylib.h"
#include "rlgl.h"
// [PROBE] 直接读取真实 GL 状态（rlgl 有自己的缓存，出问题时不能只看它的判断）。
#include "external/glad.h"
#endif

namespace
{
    // 当前生效的 GPU 后端（供主线程渲染循环调用）。同一时刻只允许一个。
    std::atomic<GSGpuBackend *> g_activeGpuBackend{nullptr};

    // 队列上限：超过就整体丢弃并重新同步，避免主线程卡顿导致内存无界增长。
    constexpr size_t kMaxQueuedCommands = 8192u;

    bool envFlag(const char *name)
    {
        const char *value = std::getenv(name);
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }
}

#if !defined(PLATFORM_VITA)

namespace
{
    constexpr int kMaxTargets = 8;
    constexpr int kMaxTextures = 96;
    constexpr int kMaxFrameHeight = 512;

    // [PROBE] PS2X_GS_GPU_PRIMLOG="210,420"：逐图元打印这些 tick 的绘制参数（最多 600 行）。
    bool shouldPrimLogTick(uint64_t tick)
    {
        static const std::vector<uint64_t> ticks = []
        {
            std::vector<uint64_t> result;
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
                    result.push_back(std::strtoull(item.c_str(), nullptr, 0));
                if (comma == std::string::npos)
                    break;
                start = comma + 1u;
            }
            return result;
        }();
        static uint64_t budget = 600u;
        if (budget == 0u || ticks.empty())
            return false;
        if (std::find(ticks.begin(), ticks.end(), tick) == ticks.end())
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
GS_VARY_OUT vec4 vColor;
GS_VARY_OUT vec2 vTexCoord;
GS_VARY_OUT float vFog;
uniform vec2 uViewport;
void main()
{
    float w = max(aPosition.z, 1.0e-6);
    vec2 ndc = vec2(aPosition.x * uViewport.x * 2.0 - 1.0,
                    aPosition.y * uViewport.y * 2.0 - 1.0);
    gl_Position = vec4(ndc * w, 0.0, w);
    vColor = aColor;
    vTexCoord = aTexCoord.xy;
    vFog = aTexCoord.z;
}
)";

    const char *kFragmentBody = R"(
GS_VARY_IN vec4 vColor;
GS_VARY_IN vec2 vTexCoord;
GS_VARY_IN float vFog;
GS_FRAG_DECL
uniform sampler2D uTexture;
uniform float uUseTexture;
uniform float uTexFunc;
uniform float uTextureHasAlpha;
uniform float uFogEnable;
uniform vec3 uFogColor;
uniform vec4 uAlphaTest;   // x=enable y=atst z=aref/255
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
    if (uCopyMode > 0.5)
    {
        GS_FRAG = GS_TEX(uTexture, vTexCoord);
        return;
    }

    vec4 c = vColor;
    if (uUseTexture > 0.5)
    {
        vec2 uv = vTexCoord;
        if (uWrapMode < 0.5) uv = mod(uv, vec2(1.0));
        else if (uWrapMode < 1.5) uv = clamp(uv, vec2(0.0), vec2(1.0));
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
        if (!pass) discard;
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
    bool dumpPng = false;
    bool verbose = false;

    unsigned int shaderId = 0u;
    unsigned int vaoId = 0u;
    unsigned int vboId = 0u;

    int attrPosition = -1;
    int attrColor = -1;
    int attrTexCoord = -1;
    int locViewport = -1;
    int locUseTexture = -1;
    int locTexture = -1;
    int locTexFunc = -1;
    int locTextureHasAlpha = -1;
    int locFogEnable = -1;
    int locFogColor = -1;
    int locAlphaTest = -1;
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
    uint64_t targetUploads = 0u;
    uint64_t dumpedTicks = 0u;
    uint64_t dumpInterval = 150u;
    uint64_t dumpLimit = 40u;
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
    bool hasPendingPresent = false;
    GSFrameReg pendingPresentFrame{};
    uint32_t pendingPresentOriginX = 0u;
    uint32_t pendingPresentOriginY = 0u;
    uint32_t pendingPresentWidth = 0u;
    uint32_t pendingPresentHeight = 0u;
    uint64_t pendingPresentTick = 0u;
    bool pendingPresentIncomplete = false;
    // 自上次 Present 以来是否有 GS 图元/clear 落到某个 target 上。
    // 没有的话，这一帧的显示内容只可能来自 VRAM（视频/传输），GL 影子不可用。
    bool frameDrawn = false;
    uint64_t presentDumpInterval = 30u;
    uint64_t presentDumpLimit = 60u;
    uint64_t presentDumps = 0u;
    int texDumpRemaining = 0;
    int texDumpWritten = 0;
    uint64_t lastReportMs = 0u;

    bool init();
    Target *acquireTarget(const GSFrameReg &frame);
    // raylib 的 rlLoadFramebuffer / rlFramebufferAttach / rlFramebufferComplete / rlUnloadFramebuffer
    // 与 rlReadTexturePixels 内部直接调用 glBindFramebuffer，不会更新 rlgl 的 currentFbo 缓存。
    // 之后 rlEnableFramebuffer 会被缓存判成"已绑定"而跳过，所有绘制就落到了默认帧缓冲上。
    // 每次这些调用之后必须回到 0，强制让缓存与真实绑定对齐。
    void resyncFramebufferBinding();
    // 统一的无条件 FBO 绑定：不参与 rlgl 的 currentFbo 缓存。
    // 排查过程中已两次证实"缓存说已绑定、实际不是"会导致整帧画到错误目标上，
    // 而一次 glBindFramebuffer 的开销远小于一整帧丢失。
    void bindFramebuffer(unsigned int framebufferId);
    unsigned int acquireTexture(const GSCpuBackend::GpuTextureView &view, bool linear);
    bool ensureScratch(Target &target);
    bool copyTargetRegion(Target &target, int x, int y, int width, int height);
    // 上屏用的双缓冲：主线程合成分辨率时必须拿到一张"不会再被写入"的纹理，
    // 否则窗口采样到正在渲染中的 target，就会出现沿对角线撕裂式闪烁。
    bool ensureDisplayTargets(int width, int height);
    bool publishToDisplay(Target &target, int x, int y, int width, int height);
    void submitVertices(const GlVertex *vertices, int count);
    void drawPrimitive(const GSPrimitiveBatch &batch);
    void clearTarget(const GSContext &context, uint32_t rgba);
    void flushTick();
    void dumpTargets(uint64_t tick);
    void syncDirtyRegions(const std::vector<GsDirtyRegion> &regions);
    void storePresent(const GSFrameReg &frame, uint32_t originX, uint32_t originY,
                      uint32_t width, uint32_t height, uint64_t tick, bool incomplete);
    void dumpPresentedFrame(const std::vector<uint8_t> *cpuPixels);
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
    dumpPresent = envFlag("PS2X_GS_GPU_PRESENT");
    displayPresent = envFlag("PS2X_GS_GPU_DISPLAY");
    if (const char *value = std::getenv("PS2X_GS_GPU_PRESENT_INTERVAL"))
        presentDumpInterval = std::max<uint64_t>(1u, std::strtoull(value, nullptr, 0));
    if (const char *value = std::getenv("PS2X_GS_GPU_PRESENT_LIMIT"))
        presentDumpLimit = std::strtoull(value, nullptr, 0);
    // 自检：把 GL 纹理本身 dump 出来，用于区分"上传数据是黑"还是"采样/uv 错"。
    if (const char *value = std::getenv("PS2X_GS_GPU_TEXDUMP"))
        texDumpRemaining = std::atoi(value);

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
    locViewport = rlGetLocationUniform(shaderId, "uViewport");
    locUseTexture = rlGetLocationUniform(shaderId, "uUseTexture");
    locTexture = rlGetLocationUniform(shaderId, "uTexture");
    locTexFunc = rlGetLocationUniform(shaderId, "uTexFunc");
    locTextureHasAlpha = rlGetLocationUniform(shaderId, "uTextureHasAlpha");
    locFogEnable = rlGetLocationUniform(shaderId, "uFogEnable");
    locFogColor = rlGetLocationUniform(shaderId, "uFogColor");
    locAlphaTest = rlGetLocationUniform(shaderId, "uAlphaTest");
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
    if (attrPosition < 0 || attrColor < 0 || attrTexCoord < 0 || locViewport < 0 || locTexture < 0 ||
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
    rlEnableVertexAttribute(static_cast<unsigned int>(attrPosition));
    rlEnableVertexAttribute(static_cast<unsigned int>(attrColor));
    rlEnableVertexAttribute(static_cast<unsigned int>(attrTexCoord));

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
    if (frame.fbw == 0u)
        return nullptr;

    for (auto &target : targets)
    {
        if (target.used && target.fbp == frame.fbp && target.fbw == frame.fbw && target.psm == frame.psm)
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

    const int width = std::min(std::max<int>(static_cast<int>(frame.fbw) * 64, 64), 1024);
    const int height = kMaxFrameHeight;

    slot->used = true;
    slot->fbp = frame.fbp;
    slot->fbw = frame.fbw;
    slot->psm = frame.psm;
    slot->width = width;
    slot->height = height;
    slot->lastUse = ++clock;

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
    rlFramebufferAttach(slot->fboId, slot->textureId, RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_TEXTURE2D, 0);
    if (!rlFramebufferComplete(slot->fboId))
    {
        RUNTIME_LOG("[gpu:gl] framebuffer incomplete fbp=" << frame.fbp
                                                          << " fbw=" << frame.fbw
                                                          << " size=" << width << "x" << height << std::endl);
        rlUnloadFramebuffer(slot->fboId);
        rlUnloadTexture(slot->textureId);
        slot->fboId = 0u;
        slot->textureId = 0u;
        slot->used = false;
        return nullptr;
    }

    // 首次使用：把 VRAM 里已有的帧缓冲内容搬进 GL 目标。
    resyncFramebufferBinding();
    decodeFrameFromVram(vram, vramSize, frame, 0, 0, width, height, uploadScratch);
    rlUpdateTexture(slot->textureId, 0, 0, width, height,
                    RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, uploadScratch.data());
    ++targetUploads;
    return slot;
}

unsigned int GsGlRenderer::acquireTexture(const GSCpuBackend::GpuTextureView &view, bool linear)
{
    const uint64_t key = (static_cast<uint64_t>(view.slot) << 40u) |
                         (static_cast<uint64_t>(view.serial) << 1u) |
                         (linear ? 1ull : 0ull);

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

    const unsigned int id = rlLoadTexture(view.rgba, view.width, view.height,
                                          RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, 1);
    if (id == 0u)
        return 0u;
    const int filter = linear ? RL_TEXTURE_FILTER_LINEAR : RL_TEXTURE_FILTER_NEAREST;
    rlTextureParameters(id, RL_TEXTURE_MIN_FILTER, filter);
    rlTextureParameters(id, RL_TEXTURE_MAG_FILTER, filter);
    rlTextureParameters(id, RL_TEXTURE_WRAP_S, RL_TEXTURE_WRAP_CLAMP);
    rlTextureParameters(id, RL_TEXTURE_WRAP_T, RL_TEXTURE_WRAP_CLAMP);
    ++textureUploads;

    slot->used = true;
    slot->key = key;
    slot->id = id;
    slot->width = view.width;
    slot->height = view.height;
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
    rlActiveTextureSlot(0);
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

    const int slot = displaySlot;
    bindFramebuffer(displayFboIds[slot]);
    rlViewport(0, 0, width, height);
    rlDisableScissorTest();
    rlColorMask(true, true, true, true);
    rlDisableColorBlend();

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
    const float noForce[4] = {0.0f, 0.0f, 0.0f, -1.0f};
    rlSetUniform(locForceColor, noForce, RL_SHADER_UNIFORM_VEC4, 1);
    const int samplerUnit = 0;
    rlSetUniform(locTexture, &samplerUnit, RL_SHADER_UNIFORM_SAMPLER2D, 1);
    rlActiveTextureSlot(0);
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

    presentedView.textureId = displayTextureIds[slot];
    presentedView.textureWidth = width;
    presentedView.textureHeight = height;
    presentedView.x = 0;
    presentedView.y = 0;
    presentedView.width = width;
    presentedView.height = height;
    hasPresentedView = true;
    displaySlot ^= 1;

    bindFramebuffer(0u);
    return true;
}

void GsGlRenderer::submitVertices(const GlVertex *vertices, int count)
{
    const auto stride = static_cast<int>(sizeof(GlVertex));
    rlUpdateVertexBuffer(vboId, vertices, count * static_cast<int>(sizeof(GlVertex)), 0);
    // 不用 rlEnableVertexArray/rlDisableVertexArray：rlgl 对 VAO 也做了缓存，
    // 一旦缓存与真实绑定不同步，这里就会在错误的 VAO 上绘制（没有任何 GL 错误，但画不出东西）。
    if (useVao)
        glBindVertexArray(vaoId);
    rlSetVertexAttribute(static_cast<unsigned int>(attrPosition), 3, RL_FLOAT, false, stride, 0);
    rlSetVertexAttribute(static_cast<unsigned int>(attrColor), 4, RL_FLOAT, false, stride, static_cast<int>(offsetof(GlVertex, r)));
    rlSetVertexAttribute(static_cast<unsigned int>(attrTexCoord), 3, RL_FLOAT, false, stride, static_cast<int>(offsetof(GlVertex, u)));
    rlEnableVertexAttribute(static_cast<unsigned int>(attrPosition));
    rlEnableVertexAttribute(static_cast<unsigned int>(attrColor));
    rlEnableVertexAttribute(static_cast<unsigned int>(attrTexCoord));
    rlDrawVertexArray(0, count);
    // 必须用 raylib 的接口收尾：rlEnableVertexArray 带缓存判断，
    // 我们裸绑 VAO 之后如果再用裸 glBindVertexArray(0) 解绑，
    // rlgl 会以为它自己的 VAO 仍然绑着，后续窗口绘制全部被跳过（表现为整窗黑屏）。
    rlEnableVertexArray(0);
}

void GsGlRenderer::drawPrimitive(const GSPrimitiveBatch &batch)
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

    // alpha 测试的 afail 只有 KEEP / FB_ONLY 能靠 discard 表达。
    const bool alphaTest = (ctx.test & 0x1u) != 0u;
    const uint32_t afail = static_cast<uint32_t>((ctx.test >> 12u) & 3u);
    if (alphaTest && (afail == 2u || afail == 3u))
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
        GSCpuBackend::GpuTextureView view;
        if (cpu == nullptr ||
            !cpu->AcquireGpuTexture(ctx, ctx.tex0, state.texa,
                                    state.textureWidth, state.textureHeight, view))
        {
            ++skippedTexture;
            return;
        }
        textureId = acquireTexture(view, state.linearFilter);
        decodedW = view.width;
        decodedH = view.height;
        if (textureId == 0u)
        {
            ++skippedTexture;
            return;
        }
        useTexture = 1.0f;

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
            // STQ：GS 的纹理坐标是 S/Q、T/Q（与 CPU 光栅化一致）。
            // 曾经把 s/t 原样送进 shader，等于只采样纹理左上角 1/q 的区域。
            const float q = (std::fabs(vertex.q) > 1.0e-8f) ? std::fabs(vertex.q) : 1.0f;
            u = vertex.s / q;
            v = vertex.t / q;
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
            out.u = 0.0f;
            out.v = 0.0f;
            if (useTexture > 0.5f)
                texCoordFor(position, out.u, out.v);
        }
    }

    if (primLog)
    {
        float minX = 1.0e9f, minY = 1.0e9f, maxX = -1.0e9f, maxY = -1.0e9f;
        float minU = 1.0e9f, minV = 1.0e9f, maxU = -1.0e9f, maxV = -1.0e9f;
        for (int i = 0; i < vertexCount; ++i)
        {
            minX = std::min(minX, vertices[i].x);
            minY = std::min(minY, vertices[i].y);
            maxX = std::max(maxX, vertices[i].x);
            maxY = std::max(maxY, vertices[i].y);
            minU = std::min(minU, vertices[i].u);
            minV = std::min(minV, vertices[i].v);
            maxU = std::max(maxU, vertices[i].u);
            maxV = std::max(maxV, vertices[i].v);
        }
        std::printf("[gpu:prim] tick=%llu fbp=%u fbw=%u psm=%u n=%d sprite=%d "
                    "scissor=%u,%u-%u,%u ofx=%.0f ofy=%.0f "
                    "tbp=0x%04x tbw=%u tw=%u th=%u tp=0x%02x tfx=%u tcc=%u tme=%d "
                    "test=0x%llx fbmsk=0x%x "
                    "tex=%u/%dx%d abe=%u alpha=0x%llx fst=%d iip=%d "
                    "pos=[%.1f,%.1f]-[%.1f,%.1f] uv=[%.3f,%.3f]-[%.3f,%.3f] "
                    "v0=(xyz=%.1f,%.1f,%.1f stq=%.4f,%.4f,%.4f rgba=%u,%u,%u,%u) "
                    "v1=(%.1f,%.1f stq=%.4f,%.4f,%.4f rgba=%u,%u,%u,%u) "
                    "v2=(%.1f,%.1f rgba=%u,%u,%u,%u)\n",
                    (unsigned long long)batch.tick, (unsigned)ctx.frame.fbp,
                    (unsigned)ctx.frame.fbw, (unsigned)ctx.frame.psm,
                    vertexCount, isSprite ? 1 : 0,
                    (unsigned)ctx.scissor.x0, (unsigned)ctx.scissor.y0,
                    (unsigned)ctx.scissor.x1, (unsigned)ctx.scissor.y1,
                    ofx, ofy,
                    (unsigned)ctx.tex0.tbp0, (unsigned)ctx.tex0.tbw,
                    (unsigned)state.textureWidth, (unsigned)state.textureHeight,
                    (unsigned)ctx.tex0.psm, (unsigned)ctx.tex0.tfx, (unsigned)ctx.tex0.tcc,
                    state.prim.tme ? 1 : 0,
                    (unsigned long long)ctx.test, (unsigned)ctx.frame.fbmsk,
                    textureId, decodedW, decodedH,
                    (unsigned)state.prim.abe, (unsigned long long)ctx.alpha,
                    (int)state.prim.fst, (int)state.prim.iip,
                    minX, minY, maxX, maxY, minU, minV, maxU, maxV,
                    batch.vertices[0].x, batch.vertices[0].y, batch.vertices[0].z,
                    batch.vertices[0].s, batch.vertices[0].t, batch.vertices[0].q,
                    (unsigned)batch.vertices[0].r, (unsigned)batch.vertices[0].g,
                    (unsigned)batch.vertices[0].b, (unsigned)batch.vertices[0].a,
                    batch.vertices[1].x, batch.vertices[1].y,
                    batch.vertices[1].s, batch.vertices[1].t, batch.vertices[1].q,
                    (unsigned)batch.vertices[1].r, (unsigned)batch.vertices[1].g,
                    (unsigned)batch.vertices[1].b, (unsigned)batch.vertices[1].a,
                    batch.vertices[2].x, batch.vertices[2].y,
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
    const float fogEnable = state.prim.fge ? 1.0f : 0.0f;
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

    rlActiveTextureSlot(1);
    rlEnableTexture(useDstTexture ? target->scratchTextureId : rlGetTextureIdDefault());
    const int dstSamplerUnit = 1;
    rlSetUniform(locDstTexture, &dstSamplerUnit, RL_SHADER_UNIFORM_SAMPLER2D, 1);

    rlActiveTextureSlot(0);
    rlEnableTexture(textureId);
    const int samplerUnit = 0;
    rlSetUniform(locTexture, &samplerUnit, RL_SHADER_UNIFORM_SAMPLER2D, 1);

    submitVertices(vertices, vertexCount);
    frameDrawn = true;
    target->drewSincePresent = true;
    ++target->drawCount;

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
            GLint boundVbo = 0;
            GLint prevVao = 0;
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
            glBindVertexArray(useVao ? vaoId : 0u);
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &boundVbo);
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
            GlVertex vboReadback[3] = {};
            glBindBuffer(GL_ARRAY_BUFFER, vboId);
            glGetBufferSubData(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(sizeof(GlVertex) * 3u), vboReadback);
            glBindVertexArray(prevVao);
            std::printf("[gpu:state] tick=%llu expectFbo=%u fbo=%d prog=%d(sid=%u) vp=%d,%d,%d,%d scissor=%d,%d,%d,%d "
                        "mask=%d%d%d%d blend=%d depth=%d attr=%d%d%d vao=%u/%d vbo=%d err=%u sprite=%d n=%d "
                        "uViewport=%.6f,%.6f uUseTex=%.1f uCopy=%.1f v0=(%.1f,%.1f,%.1f c=%.3f,%.3f,%.3f,%.3f)\n",
                        (unsigned long long)batch.tick, target->fboId, (int)fbo, (int)program, shaderId,
                        viewport[0], viewport[1], viewport[2], viewport[3],
                        scissor[0], scissor[1], scissor[2], scissor[3],
                        mask[0], mask[1], mask[2], mask[3],
                        glIsEnabled(GL_BLEND), glIsEnabled(GL_DEPTH_TEST),
                        attrEnabled[0], attrEnabled[1], attrEnabled[2],
                        vaoId, prevVao, boundVbo,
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
                // [PROBE] 同时读回本次图元的前三个顶点与片元相关 uniform，
                // 用于区分"顶点色/属性读错"与"着色器把颜色算没了"。
                GlVertex vtx[3] = {};
                GLint prevVao2 = 0;
                glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao2);
                glBindVertexArray(useVao ? vaoId : 0u);
                glBindBuffer(GL_ARRAY_BUFFER, vboId);
                glGetBufferSubData(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(sizeof(GlVertex) * 3u), vtx);
                glBindVertexArray(prevVao2);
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

    if (verbose)
    {
        static uint64_t s_logCount = 0u;
        if (s_logCount < 64u)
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
                                           << " uv0=" << vertices[0].u << "," << vertices[0].v
                                           << " rgba0=" << vertices[0].r << "," << vertices[0].g
                                           << "," << vertices[0].b << "," << vertices[0].a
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
    rlClearScreenBuffers();
    rlColorMask(true, true, true, true);
    rlDisableScissorTest();
    frameDrawn = true;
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

// 把 VRAM 的新内容回灌到同名 target。
// 传输命令在游戏线程立即写 VRAM，GL 侧的 target 是它的影子，
// 不重传就会出现"纹理/背景更新了、GL 画面没变"。
void GsGlRenderer::syncDirtyRegions(const std::vector<GsDirtyRegion> &regions)
{
    if (vram == nullptr || regions.empty())
        return;

    for (const GsDirtyRegion &region : regions)
    {
        for (Target &target : targets)
        {
            if (!target.used)
                continue;
            if (!region.all &&
                ((target.fbp << 5u) != region.base ||
                 target.fbw != std::max<uint32_t>(region.bw, 1u) ||
                 target.psm != region.psm))
            {
                continue;
            }

            int x = region.all ? 0 : region.x;
            int y = region.all ? 0 : region.y;
            int w = region.all ? target.width : region.w;
            int h = region.all ? target.height : region.h;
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
            w = std::min(w, target.width - x);
            h = std::min(h, target.height - y);
            if (w <= 0 || h <= 0)
                continue;

            GSFrameReg frame{};
            frame.fbp = target.fbp;
            frame.fbw = target.fbw;
            frame.psm = target.psm;
            decodeFrameFromVram(vram, vramSize, frame, x, y, w, h, uploadScratch);
            rlUpdateTexture(target.textureId, x, y, w, h,
                            RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, uploadScratch.data());
            ++targetUploads;
        }
    }
}

void GsGlRenderer::storePresent(const GSFrameReg &frame, uint32_t originX, uint32_t originY,
                                uint32_t width, uint32_t height, uint64_t tick, bool incomplete)
{
    if ((!dumpPresent && !displayPresent) || width == 0u || height == 0u)
        return;
    hasPendingPresent = true;
    pendingPresentFrame = frame;
    pendingPresentOriginX = originX;
    pendingPresentOriginY = originY;
    pendingPresentWidth = width;
    pendingPresentHeight = height;
    pendingPresentTick = tick;
    pendingPresentIncomplete = incomplete;
}

// 与 CPU 的 /tmp/ps2x_frame_<tick>.png 同 tick、同裁剪、同朝向。
// 我们的渲染就是把 GS 的 y 当作 GL 的 y，所以纹理第 0 行就是显示帧第 0 行。
void GsGlRenderer::dumpPresentedFrame(const std::vector<uint8_t> *cpuPixels)
{
    if (!hasPendingPresent)
        return;
    hasPendingPresent = false;

    // 精确匹配 (fbp, fbw, psm)：只按 fbp 选会命中孪生 target（同 fbp 不同 fbw/psm）。
    Target *target = nullptr;
    for (auto &entry : targets)
    {
        if (entry.used && entry.fbp == pendingPresentFrame.fbp &&
            entry.fbw == pendingPresentFrame.fbw && entry.psm == pendingPresentFrame.psm)
        {
            target = &entry;
            break;
        }
    }
    if (target == nullptr)
    {
        RUNTIME_LOG("[gpu:present] tick=" << pendingPresentTick
                                          << " fbp=" << pendingPresentFrame.fbp
                                          << " fbw=" << pendingPresentFrame.fbw
                                          << " psm=" << static_cast<uint32_t>(pendingPresentFrame.psm)
                                          << " no target" << std::endl);
        return;
    }

    const int x = std::min<int>(static_cast<int>(pendingPresentOriginX), target->width);
    const int y = std::min<int>(static_cast<int>(pendingPresentOriginY), target->height);
    const int width = std::min<int>(static_cast<int>(pendingPresentWidth), target->width - x);
    const int height = std::min<int>(static_cast<int>(pendingPresentHeight), target->height - y);
    if (width <= 0 || height <= 0)
        return;

    // 直接上屏：只记录纹理与区域，主线程绘制时直接采样这张 GL 纹理。
    if (displayPresent)
    {
        if (frameDrawn && !pendingPresentIncomplete)
        {
            // 拷到独立的双缓冲显示纹理再交给主线程：
            // 直接给 target 纹理会和正在渲染的下一帧抢同一张纹理（对角线撕裂式闪烁）。
            if (!publishToDisplay(*target, x, y, width, height))
            {
                presentedView = GsGpuPresentView{};
                hasPresentedView = false;
            }
        }
        else
        {
            // 这一帧的显示内容不是 GS 图元画出来的（OP 视频、DMA 传输），
            // 或者命令被丢弃导致 GL 帧不完整：GL 影子不可信，交回 CPU 帧。
            presentedView = GsGpuPresentView{};
            hasPresentedView = false;
        }
        frameDrawn = false;
    }

    const bool wantPng = dumpPresent && presentDumps < presentDumpLimit &&
                         pendingPresentTick != 0u &&
                         (pendingPresentTick % presentDumpInterval) == 0u;
    if (!wantPng)
        return;

    void *pixels = rlReadTexturePixels(target->textureId, target->width, target->height,
                                       RL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    if (pixels == nullptr)
        return;
    // 读回内部直接绑过 FBO，必须让 rlgl 缓存与真实绑定回到 0。
    resyncFramebufferBinding();

    std::vector<uint8_t> cropped(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
    const auto *src = static_cast<const uint8_t *>(pixels);
    for (int row = 0; row < height; ++row)
    {
        std::memcpy(cropped.data() + static_cast<size_t>(row) * static_cast<size_t>(width) * 4u,
                    src + static_cast<size_t>(y + row) * static_cast<size_t>(target->width) * 4u +
                        static_cast<size_t>(x) * 4u,
                    static_cast<size_t>(width) * 4u);
    }
    MemFree(pixels);

    Image image{};
    image.data = cropped.data();
    image.width = width;
    image.height = height;
    image.mipmaps = 1;
    image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    const std::string path = "/tmp/ps2x_gpu_frame_" + std::to_string(pendingPresentTick) + ".png";
    ExportImage(image, path.c_str());

    // CPU 成品帧来自同一条 Present 命令（同一次 Present 调用），
    // 和 GPU 帧严格对应同一 tick，不依赖主线程/游戏线程的调度时机。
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
        Image cpuImage{};
        cpuImage.data = cpuCropped.data();
        cpuImage.width = width;
        cpuImage.height = height;
        cpuImage.mipmaps = 1;
        cpuImage.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        const std::string cpuPath = "/tmp/ps2x_cpu_frame_" + std::to_string(pendingPresentTick) + ".png";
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

    RUNTIME_LOG("[gpu:present] tick=" << pendingPresentTick
                                      << " fbp=" << pendingPresentFrame.fbp
                                      << " fbw=" << pendingPresentFrame.fbw
                                      << " size=" << width << "x" << height
                                      << " origin=" << x << "," << y
                                      << " drew=" << (targetDrew ? 1 : 0)
                                      << " incomplete=" << (pendingPresentIncomplete ? 1 : 0)
                                      << " avg=" << (pixelCount != 0u ? sumR / pixelCount : 0u)
                                      << "," << (pixelCount != 0u ? sumG / pixelCount : 0u)
                                      << "," << (pixelCount != 0u ? sumB / pixelCount : 0u)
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
    if (dumpPng && dumpedTicks < dumpLimit && (currentTick % dumpInterval) == 0u)
        dumpTargets(currentTick);
    hasTick = false;
}

void GsGlRenderer::endCommands()
{
    rlDisableShader();
    rlColorMask(true, true, true, true);
    rlActiveTextureSlot(0);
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
    // 原型没有深度附件，ZBUF 相关绘制被入口丢弃；其余能力与 CPU 后端同口径。
    caps.depthTest = false;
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
}

void GSGpuBackend::Reset()
{
    m_recordedPrimitives = 0u;
    m_frameDropped = false;
    m_cpu->Reset();
}

// 阶段 2：命令入队，同时仍由 CPU 后端产生权威像素。
// GPU 输出目前是“影子渲染”，用于与 CPU 结果对拍。
void GSGpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    ++m_recordedPrimitives;
    Command command;
    command.kind = Command::Kind::Submit;
    command.batch = batch;
    command.dirty = TakeDirtyRegions();
    Enqueue(std::move(command));
    m_cpu->Submit(batch);
}

std::vector<GsDirtyRegion> GSGpuBackend::TakeDirtyRegions()
{
    std::lock_guard<std::mutex> lock(m_dirtyMutex);
    std::vector<GsDirtyRegion> out;
    out.swap(m_dirtyRegions);
    return out;
}

void GSGpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    Command command;
    command.kind = Command::Kind::LoadClut;
    command.tex0 = tex0;
    command.texclut = texclut;
    Enqueue(std::move(command));
    m_cpu->LoadClut(tex0, texclut);
}

void GSGpuBackend::Enqueue(Command &&command)
{
    std::lock_guard<std::mutex> lock(m_queueMutex);
    if (m_queue.size() >= kMaxQueuedCommands)
    {
        // 丢弃积压：CPU 后端仍是权威像素来源，画面不受影响。
        m_queue.clear();
        m_frameDropped = true;
        ++m_droppedFrames;
        // Present 本身如果撞上溢出，之前画的东西也已经丢了，必须标记为不完整。
        if (command.kind == Command::Kind::Present)
            command.presentIncomplete = true;
    }
    m_queue.push_back(std::move(command));
}

uint32_t GSGpuBackend::ExecutePendingCommands()
{
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_renderQueue.swap(m_queue);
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
        for (auto &command : m_renderQueue)
        {
            if (!command.dirty.empty())
                m_gl->syncDirtyRegions(command.dirty);

            switch (command.kind)
            {
            case Command::Kind::Submit:
                if (m_gl->dumpPng && (!m_gl->hasTick || command.batch.tick != m_gl->currentTick))
                {
                    m_gl->flushTick();
                    m_gl->currentTick = command.batch.tick;
                    m_gl->hasTick = true;
                }
                m_gl->drawPrimitive(command.batch);
                break;
            case Command::Kind::ClearFramebuffer:
                m_gl->clearTarget(command.context, command.clearColor);
                break;
            case Command::Kind::LoadClut:
                // CLUT 由 CPU 后端的解码缓存负责，GPU 侧无需单独处理。
                break;
            case Command::Kind::Present:
                // 必须当场 dump：一次 ExecutePendingCommands 可能吞掉好几个 tick 的命令，
                // 放到循环结束后再读，FBO 已经推进到更晚的画面了。
                m_gl->storePresent(command.presentFrame, command.presentOriginX,
                                   command.presentOriginY, command.presentWidth,
                                   command.presentHeight, command.presentTick,
                                   command.presentIncomplete);
                m_gl->endCommands();
                m_gl->dumpPresentedFrame(&command.presentCpuPixels);
                break;
            }
        }
        m_gl->endCommands();

        static uint64_t s_lastReport = 0u;
        const uint64_t now = static_cast<uint64_t>(GetTime() * 1000.0);
        if (now - s_lastReport >= 2000u)
        {
            s_lastReport = now;
            RUNTIME_LOG("[gpu:gl] drawn=" << m_gl->drawnPrimitives
                                          << " texUpload=" << m_gl->textureUploads
                                          << " fbUpload=" << m_gl->targetUploads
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
    // 记录目标区域，供 GPU 侧在绘制前从 VRAM 回灌。
    // direction 0=host→local，2=local→local；1（local→host）不写 VRAM。
    if (m_vram != nullptr && (command.direction == 0u || command.direction == 2u) &&
        command.trxreg.rrw != 0u && command.trxreg.rrh != 0u)
    {
        GsDirtyRegion region{};
        region.base = command.bitbltbuf.dbp;
        region.bw = command.bitbltbuf.dbw;
        region.psm = command.bitbltbuf.dpsm;
        region.x = command.trxpos.dsax;
        region.y = command.trxpos.dsay;
        region.w = command.trxreg.rrw;
        region.h = command.trxreg.rrh;

        std::lock_guard<std::mutex> lock(m_dirtyMutex);
        if (m_dirtyRegions.size() < 64u)
        {
            m_dirtyRegions.push_back(region);
        }
        else if (m_dirtyRegions.back().all == false)
        {
            // 脏区溢出：下一次绘制前把所有 target 全量重传。
            GsDirtyRegion all{};
            all.all = true;
            m_dirtyRegions.push_back(all);
        }
    }
    m_cpu->BeginTransfer(command);
}

void GSGpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    m_cpu->UploadImage(data, sizeBytes);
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
    // CPU 仍是权威画面；同时把本次显示的缓冲信息排进队列，
    // 由渲染线程按同样的裁剪 dump 出 GPU 成品帧，供同 tick 对拍。
    PresentationFrame frame = m_cpu->Present(request);
    if (frame.width != 0u && frame.height != 0u)
    {
        static const bool s_dumpPresent = envFlag("PS2X_GS_GPU_PRESENT");
        Command command;
        command.kind = Command::Kind::Present;
        command.presentFbp = frame.sourceFbp;
        command.presentFrame = frame.sourceFrame;
        command.presentOriginX = frame.sourceOriginX;
        command.presentOriginY = frame.sourceOriginY;
        command.presentWidth = frame.width;
        command.presentHeight = frame.height;
        command.presentTick = request.vsyncTick;
        command.presentIncomplete = m_frameDropped;
        m_frameDropped = false;
        command.dirty = TakeDirtyRegions();
        if (s_dumpPresent)
            command.presentCpuPixels = frame.pixels;
        Enqueue(std::move(command));
    }
    return frame;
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
