#!/usr/bin/env bash
# 构建运行时（GL33 / ES2 二选一，缺省 gl33）。
# 用法: bash tools/build.sh [gl33|es2] [--configure] [--recomp] [ninja 目标...]
# 依赖复用 work/deps（离线，不需要网络）。
set -euo pipefail

usage() {
    echo "用法: bash tools/build.sh [gl33|es2] [--configure] [--recomp] [ninja 目标...]"
    echo "  gl33        桌面 OpenGL 3.3（缺省），目录 work/ps2x-build"
    echo "  es2         桌面 GLES2（PSV 后端预演），目录 work/ps2x-build-es2"
    echo "  --configure 强制重新运行 cmake 配置"
    echo "  --recomp    同时构建 ps2_recomp（首次转译前需要）"
    echo "  目标        缺省 ps2EntryRunner，可传多个 ninja 目标"
}

BACKEND=gl33
FORCE_CONFIGURE=OFF
BUILD_RECOMP=OFF
TARGETS=()
for arg in "$@"; do
    case "$arg" in
        gl33|es2) BACKEND="$arg" ;;
        --configure) FORCE_CONFIGURE=ON ;;
        --recomp) BUILD_RECOMP=ON; FORCE_CONFIGURE=ON ;;
        -h|--help) usage; exit 0 ;;
        *) TARGETS+=("$arg") ;;
    esac
done
[ ${#TARGETS[@]} -eq 0 ] && TARGETS=(ps2EntryRunner)

if [ "$BACKEND" = es2 ]; then
    BUILD_DIR_NAME="ps2x-build-es2"
    GLES2=ON
else
    BUILD_DIR_NAME="ps2x-build"
    GLES2=OFF
fi

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$ROOT/work/$BUILD_DIR_NAME"
DEPS="$ROOT/work/deps"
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
    -DPS2X_ENABLE_AGRESSIVE_LOGS="${PS2X_AGRESSIVE_LOGS:-OFF}"
    -DPS2X_ENABLE_DEBUG_UI=OFF
    -DPS2X_BUILD_RECOMP="$BUILD_RECOMP"
    -DPS2X_BUILD_ANALYZER=OFF
    -DPS2X_BUILD_TEST=OFF
    -DPS2X_BUILD_STUDIO=OFF
    -DFETCHCONTENT_FULLY_DISCONNECTED=ON
    -DFETCHCONTENT_SOURCE_DIR_RAYLIB="$DEPS/raylib-src"
)

if [ -f "$BUILD_DIR/CMakeCache.txt" ]; then
    CACHED_RECOMP=$(sed -n 's/^PS2X_BUILD_RECOMP:BOOL=//p' "$BUILD_DIR/CMakeCache.txt")
    if [ -n "$CACHED_RECOMP" ] && [ "$CACHED_RECOMP" != "$BUILD_RECOMP" ]; then
        FORCE_CONFIGURE=ON
    fi
    CACHED_AGGR=$(sed -n 's/^PS2X_ENABLE_AGRESSIVE_LOGS:BOOL=//p' "$BUILD_DIR/CMakeCache.txt")
    if [ -n "$CACHED_AGGR" ] && [ "$CACHED_AGGR" != "${PS2X_AGRESSIVE_LOGS:-OFF}" ]; then
        FORCE_CONFIGURE=ON
    fi
fi

if [ "$FORCE_CONFIGURE" = ON ] || [ ! -f "$BUILD_DIR/build.ninja" ]; then
    cmake -S "$ROOT/work/ps2x" -B "$BUILD_DIR" -G Ninja "${CONFIGURE_ARGS[@]}" 2>&1 | tee -a "$LOG"
fi

ninja -C "$BUILD_DIR" "${TARGETS[@]}" 2>&1 | tee -a "$LOG"
echo "[build:$BACKEND] done in $(( $(date +%s) - START ))s" | tee -a "$LOG"
