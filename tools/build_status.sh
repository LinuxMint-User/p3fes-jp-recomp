#!/bin/bash
# 看构建进度：编译脚本会把 ninja 的每步输出（`[N/M] ...`）写进 /tmp/ps2x-build-*.log。
# 随时执行这个脚本即可，不需要开系统监视器。
set -uo pipefail

LOG=$(ls -t /tmp/ps2x-build-*.log 2>/dev/null | head -1)
if [ -z "$LOG" ]; then
    echo "还没有构建日志（先跑 bash tools/build.sh gl33 或 bash tools/build.sh es2）"
    exit 0
fi

if pgrep -f "ninja -C" >/dev/null 2>&1; then
    STATE="编译中"
else
    STATE="未在编译"
fi
CC=$(pgrep -c -x cc1plus 2>/dev/null)
LAST_STEP=$(grep -o '\[[0-9]*/[0-9]*\]' "$LOG" | tail -1)

echo "日志: $LOG"
echo "状态: $STATE   进度: ${LAST_STEP:-无}   并行编译器: ${CC:-0}   日志更新: $(date -r "$LOG" '+%T')"
echo "--- 最近 8 行 ---"
tail -n 8 "$LOG"
