#!/usr/bin/env bash
# 增量构建 ps2EntryRunner。
# 注意：这里用 ninja 默认的并行度（= 全部核心数），不要再手动传 -j8 之类，
# 机器有 12 核，写死 -j8 会白留 4 个核。
set -euo pipefail

cd "$(dirname "$0")"

cmake --build work/ps2x-build --target ps2EntryRunner

echo "build ok: work/ps2x-build/ps2xRuntime/ps2EntryRunner"
