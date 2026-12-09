#!/usr/bin/env bash
# 转译完整性闸门（静态只读）。
# 用法: bash tools/gate_translation.sh [tag]   缺省检查 work/recomp/output
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TAG="${1:-}"
if [ -n "$TAG" ]; then
    OUT="$ROOT/work/recomp/out/$TAG"
else
    OUT="$(readlink -f "$ROOT/work/recomp/output")"
fi

[ -d "$OUT" ] || { echo "[gate] 找不到产物目录: $OUT"; exit 2; }
echo "[gate] 检查: $OUT"
rc=0

# 1) 清单校验
if [ -f "$OUT/MANIFEST.sha256" ]; then
    ( cd "$OUT" && sha256sum --quiet -c MANIFEST.sha256 ) || { echo "[gate] 清单校验失败"; rc=1; }
else
    echo "[gate] 无 MANIFEST.sha256（跳过清单校验）"
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# 2) 调用目标覆盖：被调用的 sub_XXXXXXXX 是否都有定义
grep -rhoE 'sub_[0-9A-Fa-f]{8}_0x[0-9a-fA-F]+' "$OUT" --include='*.cpp' | sort -u > "$TMP/called.txt" || true
grep -rhoE '^void sub_[0-9A-Fa-f]{8}_0x[0-9a-fA-F]+' "$OUT" --include='*.cpp' | awk '{print $2}' | sort -u > "$TMP/defined.txt" || true
RUNNER="$ROOT/work/ps2x/ps2xRuntime/src/runner/register_functions.cpp"
if [ -f "$RUNNER" ]; then
    grep -hoE '^void sub_[0-9A-Fa-f]{8}_0x[0-9a-fA-F]+' "$RUNNER" | awk '{print $2}' | sort -u >> "$TMP/defined.txt"
fi
sort -u -o "$TMP/defined.txt" "$TMP/defined.txt"
comm -23 "$TMP/called.txt" "$TMP/defined.txt" > "$TMP/missing.txt"
n_missing=$(wc -l < "$TMP/missing.txt")
if [ "$n_missing" -gt 0 ]; then
    echo "[gate] 被调用但没有定义的函数: $n_missing"
    head -n 10 "$TMP/missing.txt"
    rc=1
fi

# 3) 跳过函数统计（只报告）
n_skip=$(grep -rho 'TODO_NAMED' "$OUT" --include='*.cpp' | wc -l)
echo "[gate] TODO_NAMED 占位: $n_skip"

if [ "$rc" -eq 0 ]; then
    echo "[gate] PASS"
else
    echo "[gate] FAIL"
fi
exit "$rc"
