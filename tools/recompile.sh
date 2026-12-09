#!/usr/bin/env bash
# 生成一版新的转译产物：work/recomp/out/<tag>/，永不覆盖已有版本。
# 用法: bash tools/recompile.sh <tag>    例如: bash tools/recompile.sh 2026-12-09_1400
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TAG="${1:-}"
[ -n "$TAG" ] || { echo "用法: bash tools/recompile.sh <tag>"; exit 1; }

CFG="$ROOT/work/recomp/p3fes.toml"
OUT="$ROOT/work/recomp/out/$TAG"
MANIFESTS="$ROOT/work/recomp/manifests"
RECOMP="$ROOT/work/ps2x-build/ps2xRecomp/ps2_recomp"
HEADERS=("$ROOT/work/ps2x/ps2xRuntime/include/ps2_recompiled_functions.h"
         "$ROOT/work/ps2x/ps2xRuntime/include/ps2_recompiled_stubs.h")

[ -f "$CFG" ] || { echo "缺少配置: $CFG"; exit 1; }
[ -x "$RECOMP" ] || { echo "缺少重编译器: $RECOMP"; exit 1; }
[ -f "$ROOT/work/jp/SLPM_666.90" ] || { echo "缺少游戏 ELF: work/jp/SLPM_666.90"; exit 1; }
[ -e "$OUT" ] && { echo "版本已存在，拒绝覆盖: $OUT"; exit 1; }

mkdir -p "$OUT" "$MANIFESTS"
sed "s#^output = .*#output = \"$OUT/\"#" "$CFG" > "$OUT/p3fes.toml"

echo "[recompile] 生成 $TAG ..."
(cd "$ROOT" && "$RECOMP" "$OUT/p3fes.toml")

for h in "${HEADERS[@]}"; do
    cp "$OUT/$(basename "$h")" "$h"
done

{
    echo "tag=$TAG"
    echo "generated=$(date -Is)"
    sha256sum "$CFG" "$RECOMP" "$ROOT/work/jp/SLPM_666.90"
    echo "files=$(find "$OUT" -type f | wc -l)"
} > "$MANIFESTS/$TAG.txt"
(cd "$OUT" && find . -type f ! -name 'MANIFEST*' -print0 | sort -z | xargs -0 sha256sum > MANIFEST.sha256)

echo "[recompile] 完成: $OUT"
echo "[recompile] 切换构建输入: ln -sfn out/$TAG $ROOT/work/recomp/output"
