#!/usr/bin/env bash
# 用法：tools/patched-coro.sh <输出目录>（会重新创建该目录）
# 从 CORO_REPO 的指定提交导出源码，叠加本地协程协议检查。
set -euo pipefail
out=$1
tools=$(cd "$(dirname "$0")" && pwd)
CORO_REPO=${CORO_REPO:-/workspace/coro}
CORO_ISSUES=${CORO_ISSUES:-$tools/coro-patches}
CORO_COMMIT=$(<"$tools/coro-commit.txt")
rm -rf "$out"
mkdir -p "$out"
git -C "$CORO_REPO" archive "$CORO_COMMIT" | tar -x -C "$out"
# TMPDIR 可能在另一个仓库里。禁止向上查找仓库，避免 git apply 按子目录过滤掉补丁。
GIT_CEILING_DIRECTORIES=$(cd "$out/.." && pwd -P) \
    git -C "$out" apply < "$CORO_ISSUES/02-d9-ill-formed-accepted/fix.patch"
