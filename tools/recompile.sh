#!/usr/bin/env bash
# 生成一版新的转译产物：work/recomp/out/<tag>/，永不覆盖已有版本。
# 用法: bash tools/recompile.sh [tag]    tag 缺省为当前时间 YYYY-MM-DD_HHMM
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TAG="${1:-$(date +%Y-%m-%d_%H%M)}"

CFG="$ROOT/work/recomp/p3fes.toml"
OUT="$ROOT/work/recomp/out/$TAG"
MANIFESTS="$ROOT/work/recomp/manifests"
HEADERS=("$ROOT/work/ps2x/ps2xRuntime/include/ps2_recompiled_functions.h"
         "$ROOT/work/ps2x/ps2xRuntime/include/ps2_recompiled_stubs.h")

RECOMP=""
for dir in ps2x-build ps2x-build-es2; do
    candidate="$ROOT/work/$dir/ps2xRecomp/ps2_recomp"
    if [ -x "$candidate" ]; then
        RECOMP="$candidate"
        break
    fi
done

if [ -z "$RECOMP" ]; then
    echo "[recompile] 未找到 ps2_recomp，先构建重编译器（首次需要）..."
    bash "$ROOT/tools/build.sh" gl33 --recomp ps2_recomp
    for dir in ps2x-build ps2x-build-es2; do
        candidate="$ROOT/work/$dir/ps2xRecomp/ps2_recomp"
        if [ -x "$candidate" ]; then
            RECOMP="$candidate"
            break
        fi
    done
fi

[ -f "$CFG" ] || { echo "缺少配置: $CFG"; exit 1; }
[ -n "$RECOMP" ] || { echo "缺少重编译器（先构建一次 ps2xRecomp）"; exit 1; }
[ -f "$ROOT/work/jp/SLPM_666.90" ] || { echo "缺少游戏 ELF: work/jp/SLPM_666.90"; exit 1; }
[ -e "$OUT" ] && { echo "版本已存在，拒绝覆盖: $OUT"; exit 1; }

mkdir -p "$OUT" "$MANIFESTS"
sed "s#^output = .*#output = \"$OUT/\"#" "$CFG" > "$OUT/p3fes.toml"

echo "[recompile] 生成 $TAG ..."
(cd "$ROOT" && "$RECOMP" "$OUT/p3fes.toml")

for h in "${HEADERS[@]}"; do
    cp "$OUT/$(basename "$h")" "$h"
done
# 函数注册表是构建输入（CMake 只编译 src/runner 下这份，产物里的同名文件被排除）。
# 漏拷贝会继续用上一版函数表：新增入口在产物里存在、运行时仍报 missing-target。
cp "$OUT/register_functions.cpp" "$ROOT/work/ps2x/ps2xRuntime/src/runner/register_functions.cpp"

{
    echo "tag=$TAG"
    echo "generated=$(date -Is)"
    sha256sum "$CFG" "$RECOMP" "$ROOT/work/jp/SLPM_666.90"
    echo "files=$(find "$OUT" -type f | wc -l)"
} > "$MANIFESTS/$TAG.txt"
(cd "$OUT" && find . -type f ! -name 'MANIFEST*' -print0 | sort -z | xargs -0 sha256sum > MANIFEST.sha256)

echo "[recompile] 完成: $OUT"
echo "[recompile] 切换构建输入: ln -sfn out/$TAG $ROOT/work/recomp/output"
