#!/bin/bash
# 裸运行（不带调试环境变量）：bash run.sh [gl33|es2]
# 在“你自己的终端”里运行：由你手动操作窗口，日志同时写到 /tmp/run_user.log 供 AI 分析
# 需要一组调试环境变量时用 tools/run_env.sh（参数在 tools/run.env）
# 后端：缺省 gl33；PS2X_RUNNER_BIN 可直接指定任意二进制（优先于参数）
# 键位：←/→ 移动光标；C 或 ESC = ○；X/空格 = ×；回车 = Start
BACKEND="${1:-gl33}"
case "$BACKEND" in
    gl33) RUNNER="../ps2x-build/ps2xRuntime/ps2EntryRunner" ;;
    es2)  RUNNER="../ps2x-build-es2/ps2xRuntime/ps2EntryRunner" ;;
    -h|--help)
        echo "用法: bash run.sh [gl33|es2]"
        echo "  不带参数缺省 gl33；日志写到 /tmp/run_user.log"
        echo "  键位：←/→ 移动光标；C 或 ESC = ○；X/空格 = ×；回车 = Start"
        echo "  需要调试环境变量时改用 bash tools/run_env.sh [gl33|es2]"
        exit 0
        ;;
    *)
        echo "用法: bash run.sh [gl33|es2]" >&2
        exit 1
        ;;
esac
cd "/run/media/echan/DATA/项目/GitHub Projects/P3FES-port2psv-project/work/game" || exit 1
echo "[user] start $(date) backend=${BACKEND}" | tee /tmp/run_user.log
"${PS2X_RUNNER_BIN:-$RUNNER}" SLPM_666.90 2>&1 | tee -a /tmp/run_user.log
RUN_EXIT=${PIPESTATUS[0]}
echo "[user] exit ${RUN_EXIT} $(date)" | tee -a /tmp/run_user.log
