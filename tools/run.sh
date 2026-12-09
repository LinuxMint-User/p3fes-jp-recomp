#!/usr/bin/env bash
# 运行游戏：bash tools/run.sh [gl33|es2] [--env]
#   --env  加载 tools/run.env 里的调试变量；缺省裸跑
# 日志同时写到 /tmp/run_user.log；键位：←/→ 移动，C/ESC=○，X/空格=×，回车=Start
set -uo pipefail

usage() {
    echo "用法: bash tools/run.sh [gl33|es2] [--env]"
    echo "  gl33   桌面 OpenGL 3.3（缺省）"
    echo "  es2    桌面 GLES2"
    echo "  --env  加载 tools/run.env 的调试环境变量"
    echo "  日志: /tmp/run_user.log"
}

BACKEND=gl33
BACKEND_SET=0
USE_ENV=0
for arg in "$@"; do
    case "$arg" in
        gl33|es2) BACKEND="$arg"; BACKEND_SET=1 ;;
        --env) USE_ENV=1 ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; exit 1 ;;
    esac
done

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [ "$USE_ENV" = 1 ]; then
    ENV_FILE="$HERE/run.env"
    [ -f "$ENV_FILE" ] || { echo "缺少 $ENV_FILE" >&2; exit 1; }
    set -a
    # shellcheck disable=SC1090
    . "$ENV_FILE"
    set +a
    [ "$BACKEND_SET" = 1 ] && unset PS2X_RUNNER_BIN
fi

case "$BACKEND" in
    gl33) RUNNER="../ps2x-build/ps2xRuntime/ps2EntryRunner" ;;
    es2)  RUNNER="../ps2x-build-es2/ps2xRuntime/ps2EntryRunner" ;;
esac

cd "$HERE/../work/game" || exit 1
LOG=/tmp/run_user.log
echo "[user] start $(date) backend=${BACKEND} env=${USE_ENV}" | tee "$LOG"

CMD=("${PS2X_RUNNER_BIN:-$RUNNER}" SLPM_666.90)
if [ "${RUN_SECONDS:-0}" -gt 0 ] 2>/dev/null; then
    timeout "$RUN_SECONDS" "${CMD[@]}" 2>&1 | tee -a "$LOG"
else
    "${CMD[@]}" 2>&1 | tee -a "$LOG"
fi
RUN_EXIT=${PIPESTATUS[0]}
echo "[user] exit ${RUN_EXIT} $(date)" | tee -a "$LOG"
