#!/usr/bin/env bash
# 查询上游 PS2Recomp 更新：只报告，不合并、不改工作区。
# 用法: bash tools/sync_upstream.sh
set -euo pipefail

URL="${PS2X_UPSTREAM_URL:-https://github.com/ran-j/PS2Recomp.git}"
CACHE="${PS2X_UPSTREAM_CACHE:-/tmp/ps2recomp-upstream.git}"
SINCE="${PS2X_UPSTREAM_SINCE:-2026-11-15}"

if [ ! -d "$CACHE" ]; then
    echo "[sync] 建立上游缓存：$CACHE"
    git clone --bare --filter=blob:none --depth 300 "$URL" "$CACHE"
fi
git -C "$CACHE" fetch --depth 300 origin '+refs/heads/*:refs/remotes/origin/*' >/dev/null 2>&1 || true

BRANCH="origin/main"
git -C "$CACHE" rev-parse --verify "$BRANCH" >/dev/null 2>&1 || BRANCH="origin/master"

echo "[sync] 上游 HEAD: $(git -C "$CACHE" rev-parse --short "$BRANCH")"
echo "[sync] $SINCE 之后触及转译器的提交："
git -C "$CACHE" log --date=short --format='%h %ad %s' --since="$SINCE" "$BRANCH" -- ps2xRecomp ps2xAnalyzer || true
echo
echo "[sync] 本地相对上游的改动请查：git log f891b34..legacy/route-b -- work/ps2x"
echo "[sync] 决定升级后，按 work/ps2x/UPSTREAM.md 的记录流程执行。"
