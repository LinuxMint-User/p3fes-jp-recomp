#ifndef PS2_PROBE_STATS_H
#define PS2_PROBE_STATS_H

#include <cstdint>

// [M2 3D 诊断] 临时探针累计量。单独成头，避免污染 ps2_memory.h / ps2_vu1.h
// （它们经 ps2_runtime.h 被 1 万多个生成 cpp 包含，改动会触发全量重编）。

// VIF1 命令流累计量，配合 [3d] 摘要判断 3D 数据有没有送进 VU1。
struct VIFProbeStats
{
    uint64_t calls = 0;
    uint64_t bytes = 0;
    uint64_t mscal = 0;
    uint64_t mscnt = 0;
    uint64_t mpg = 0;
    uint64_t mpgBytes = 0;
    uint64_t directBytes = 0;
    uint64_t unpack = 0;
};

VIFProbeStats getVIFProbeStats();

// VU1 运行期累计量。用来区分「没被 kick / kick 了没产出 XGKICK / 产出了但 GS 没画」。
struct VU1ProbeStats
{
    uint64_t msacals = 0;
    uint64_t instructions = 0;
    uint64_t maxCyclesPerKick = 0;
    uint64_t reservedHits = 0;
    uint32_t lastReservedPc = 0;
    uint32_t lastReservedInstruction = 0;
    uint64_t xgkicks = 0;
    uint64_t xgkickBytes = 0;
    uint64_t xgkickAborts = 0;
    uint64_t stallD = 0;
    uint64_t stallT = 0;
    uint64_t budgetHits = 0;
    uint32_t codePairs = 0;
    uint32_t codeHash = 0;
    uint32_t lastKickPc = 0;
    uint32_t lastKickTop = 0;
};

VU1ProbeStats getVU1ProbeStats();

#endif
