#!/bin/bash
# 构建脚本（GL33 / ES2 二选一，缺省 gl33）。
# 用法：bash tools/build.sh [gl33|es2] [--configure] [ninja 目标...]
#       缺省构建 ps2EntryRunner；--configure 强制重新配置。
# 只构建运行时；依赖复用 work/deps（离线，不需要网络）。
set -euo pipefail

FORCE_CONFIGURE=OFF
# --configure 允许出现在后端参数之前（bash tools/build.sh --configure）。
if [ "${1:-}" = "--configure" ]; then
    FORCE_CONFIGURE=ON
    shift
fi

BACKEND="${1:-gl33}"
case "$BACKEND" in
    gl33)
        BUILD_DIR_NAME="ps2x-build"
        GLES2=OFF
        ;;
    es2)
        BUILD_DIR_NAME="ps2x-build-es2"
        GLES2=ON
        ;;
    -h|--help)
        echo "用法: bash tools/build.sh [gl33|es2] [--configure] [ninja 目标...]"
        echo "  gl33        桌面 OpenGL 3.3 构建（缺省），目录 work/ps2x-build"
        echo "  es2         桌面 GLES2 构建，目录 work/ps2x-build-es2"
        echo "  --configure 强制重新运行 cmake 配置"
        echo "  目标        缺省 ps2EntryRunner，可传多个 ninja 目标"
        exit 0
        ;;
    *)
        echo "用法: bash tools/build.sh [gl33|es2] [--configure] [ninja 目标...]" >&2
        exit 1
        ;;
esac
# 只在确实带了后端参数时 shift，否则空脚本参数会让 shift 返回非零、配合 set -e 直接静默退出。
if [ $# -gt 0 ]; then
    shift
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="$ROOT/work/$BUILD_DIR_NAME"
DEPS="$ROOT/work/deps"
# 进度同时写进这个文件：ninja 每步一行 `[N/M] ...`，AI 跑编译时也能随时看，
# 用户在 IDE 里打开它就能知道编到哪、卡没卡。
LOG="${PS2X_BUILD_LOG:-/tmp/ps2x-build-${BACKEND}.log}"
: > "$LOG"
START=$(date +%s)
echo "[build:$BACKEND] $(date '+%F %T') -> $BUILD_DIR"
echo "[build:$BACKEND] log: $LOG"
trap 'echo "[build:$BACKEND] FAILED after $(( $(date +%s) - START ))s (see $LOG)" | tee -a "$LOG"' ERR

CONFIGURE_ARGS=(
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_CXX_FLAGS=-march=native
    -DCMAKE_C_COMPILER_LAUNCHER=ccache
    -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
    -DPS2X_ENABLE_RUNNER_PCH=OFF
    -DPS2X_GLES2="$GLES2"
    -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF
    -DPS2X_ENABLE_DEBUG_UI=OFF
    -DPS2X_BUILD_RECOMP=OFF
    -DPS2X_BUILD_ANALYZER=OFF
    -DPS2X_BUILD_TEST=OFF
    -DPS2X_BUILD_STUDIO=OFF
    -DFETCHCONTENT_FULLY_DISCONNECTED=ON
    -DFETCHCONTENT_SOURCE_DIR_RAYLIB="$DEPS/raylib-src"
)

# --configure 也可以出现在后端参数之后（bash tools/build.sh es2 --configure）。
if [ "${1:-}" = "--configure" ]; then
    FORCE_CONFIGURE=ON
    shift
fi

if [ "$FORCE_CONFIGURE" = ON ] || [ ! -f "$BUILD_DIR/build.ninja" ]; then
    cmake -S "$ROOT/work/ps2x" -B "$BUILD_DIR" -G Ninja "${CONFIGURE_ARGS[@]}" 2>&1 | tee -a "$LOG"
fi

# tee 会同时打到终端和日志；pipefail 保证 ninja 失败时脚本仍然失败。
ninja -C "$BUILD_DIR" "${@:-ps2EntryRunner}" 2>&1 | tee -a "$LOG"
echo "[build:$BACKEND] done in $(( $(date +%s) - START ))s" | tee -a "$LOG"
