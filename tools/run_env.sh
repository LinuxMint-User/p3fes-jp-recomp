#!/bin/bash
# 带调试环境变量运行：bash tools/run_env.sh [gl33|es2]
# 环境变量统一写在 tools/run.env（一次只改一行），不需要每次在命令行拼一长串变量。
# 后端缺省 gl33；显式传参时忽略 env 里的 PS2X_RUNNER_BIN。
# RUN_SECONDS > 0 时自动超时退出（0 或缺省 = 一直运行，手动关窗）。
set -a
ENV_FILE="$(dirname "$0")/run.env"
[ -f "$ENV_FILE" ] && . "$ENV_FILE"
set +a
case "${1:-}" in
    -h|--help)
        echo "用法: bash tools/run_env.sh [gl33|es2]"
        echo "  读取 tools/run.env 里的调试环境变量后调用 run.sh；缺省 gl33"
        echo "  RUN_SECONDS>0 时自动超时退出（当前 RUN_SECONDS=${RUN_SECONDS:-0}）"
        exit 0
        ;;
esac
BACKEND="${1:-gl33}"
[ -n "$1" ] && unset PS2X_RUNNER_BIN
cd "$(dirname "$0")/.." || exit 1
if [ "${RUN_SECONDS:-0}" -gt 0 ] 2>/dev/null; then
    exec timeout "$RUN_SECONDS" bash "$(dirname "$0")/run.sh" "$BACKEND"
fi
exec bash "$(dirname "$0")/run.sh" "$BACKEND"
