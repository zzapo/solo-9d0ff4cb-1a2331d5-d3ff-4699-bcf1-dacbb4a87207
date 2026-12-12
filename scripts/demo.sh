#!/usr/bin/env bash
# 端到端演示：对运行中的试跑服务依次提交混跑（A 先装）与隔离两轮试跑。
# 用法: scripts/demo.sh [服务基址，默认 http://127.0.0.1:8080]
set -euo pipefail

BASE="${1:-http://127.0.0.1:8080}"
HERE="$(cd "$(dirname "$0")" && pwd)"

echo "== 健康检查 =="
curl -fsS "$BASE/healthz" | python3 -m json.tool

echo
echo "== 混跑（装载顺序 A -> B），期望读数 20, 20, 12, 12 =="
curl -fsS -X POST "$BASE/api/runs" \
    -H 'Content-Type: application/json' \
    --data-binary @"$HERE/../examples/mixed_a_first.json" | python3 -m json.tool

echo
echo "== 隔离（各自独立进程/独立零点），期望读数 20, 30, 12, 30 =="
curl -fsS -X POST "$BASE/api/runs" \
    -H 'Content-Type: application/json' \
    --data-binary @"$HERE/../examples/isolated.json" | python3 -m json.tool
