#!/bin/bash
# 项目内固定副本：bash run_user.sh
# 在“你自己的终端”里运行：由你手动操作窗口，日志同时写到 /tmp/run_user.log 供 AI 分析
# 键位：←/→ 移动光标；C 或 ESC = ○；X/空格 = ×；回车 = Start
cd "/run/media/echan/DATA/项目/GitHub Projects/P3FES-port2psv-project/work/game" || exit 1
echo "[user] start $(date)" | tee /tmp/run_user.log
# PS2X_RUNNER_BIN 可切换二进制（默认 GL33 构建；ES2 构建传 ../ps2x-build-es2/ps2xRuntime/ps2EntryRunner）
"${PS2X_RUNNER_BIN:-../ps2x-build/ps2xRuntime/ps2EntryRunner}" SLPM_666.90 2>&1 | tee -a /tmp/run_user.log
RUN_EXIT=${PIPESTATUS[0]}
echo "[user] exit ${RUN_EXIT} $(date)" | tee -a /tmp/run_user.log
