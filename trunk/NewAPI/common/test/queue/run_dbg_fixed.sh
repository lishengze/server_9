#!/usr/bin/env bash
# 诊断：que_ccw_fixed 多写者丢数据/卡死现场取证
set -u
cd "$(dirname "$0")/.."
g++ -std=c++17 -O2 -g -I../include -pthread queue/dbg_ccw_fixed.cpp ../src/mutils.cpp -o /tmp/dbg_ccw_fixed || exit 1
echo "=== 4W 1200 cap8192 ==="
/tmp/dbg_ccw_fixed 4 1200 8192 3
echo "rc=$?"
echo "=== 4W 600 cap64 (强制多圈回绕) ==="
/tmp/dbg_ccw_fixed 4 600 64 3
echo "rc=$?"
echo "=== 2W 500 cap8 (极小容量) ==="
/tmp/dbg_ccw_fixed 2 500 8 3
echo "rc=$?"
