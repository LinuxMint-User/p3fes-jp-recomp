#!/usr/bin/env bash
# 下载 tools/ 下不入库的第三方工具：Ghidra 11.4.1 + Temurin JDK 21.0.13+9。
# 已存在则跳过；目录与 tools/README.md 一致。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TOOLCHAIN="$ROOT/toolchain"
GHIDRA_DIR="$TOOLCHAIN/ghidra_11.4.1_PUBLIC"
JDK_DIR="$TOOLCHAIN/jdk-21.0.13+9"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

mkdir -p "$TOOLCHAIN"

need() {
    command -v "$1" >/dev/null 2>&1 || { echo "缺少命令: $1" >&2; exit 1; }
}
need curl
need tar
need unzip
need python3

if [ ! -d "$JDK_DIR" ]; then
    echo "下载 Temurin JDK 21.0.13+9 ..."
    curl -fL --retry 3 -o "$TMP/jdk.tar.gz" \
        "https://api.adoptium.net/v3/binary/version/jdk-21.0.13%2B9/linux/x64/jdk/hotspot/normal/eclipse"
    tar -xzf "$TMP/jdk.tar.gz" -C "$TOOLCHAIN"
else
    echo "已存在: $JDK_DIR"
fi

if [ ! -d "$GHIDRA_DIR" ]; then
    echo "查询 Ghidra 11.4.1 下载地址 ..."
    url=$(curl -fsSL "https://api.github.com/repos/NationalSecurityAgency/ghidra/releases/tags/Ghidra_11.4.1_build" \
        | python3 -c 'import json,sys; print(next(a["browser_download_url"] for a in json.load(sys.stdin)["assets"] if a["name"].endswith(".zip")))')
    if [ -z "$url" ]; then
        echo "无法解析 Ghidra 下载地址，请手动下载并解压到 $TOOLCHAIN" >&2
        exit 1
    fi
    echo "下载 $url"
    curl -fL --retry 3 -o "$TMP/ghidra.zip" "$url"
    unzip -q "$TMP/ghidra.zip" -d "$TOOLCHAIN"
else
    echo "已存在: $GHIDRA_DIR"
fi

echo "完成。Ghidra 运行时请设置 JAVA_HOME=$JDK_DIR"
