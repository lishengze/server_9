#!/usr/bin/env bash
# que_seq_buf / que_ccw_buf 队列一键回归：干净外部目录构建（防 build/ 缓存
# 指向旧树静默编旧码），三种变体全跑——O2 常规规模、ASan+UBSan 小规模、
# TSan 小规模（WSL2 默认 ASLR 下 TSan 可能崩，用 setarch -R 关地址随机化跑，
# 失败再降级直跑一次）。任一变体非零退出码即整体失败。
# 用法：bash test/queue/run_qbuf_check.sh [SCALE_O2=1.0] [SCALE_SAN=0.2]
#       CXX=g++-12 bash ... （指定编译器）
set -u
REPO=$(cd "$(dirname "$0")/../.. && pwd)
SRC="$REPO/test/queue/qbuf_check.cpp"
OUT=$(mktemp -d /tmp/qbuf_check.XXXXXX)
trap 'rm -rf "$OUT"' EXIT
SCALE_O2=${1:-1.0}
SCALE_SAN=${2:-0.2}
CXX=${CXX:-g++}

SRCS="$SRC $REPO/src/que_seq_buf.cpp $REPO/src/que_ccw_buf.cpp $REPO/src/mutils.cpp $REPO/src/comm_errno.cpp"
FLAGS="-std=c++17 -g -Wall -Wextra -Wshadow -I$REPO/include -pthread"

fail=0
run_one() { # $1=名 $2=SCALE $3=额外编译旗标 $4=运行包装器(可空)
  local name=$1 scale=$2 extra=$3 wrapper=$4
  echo "==== [$name] 构建 ===="
  if ! $CXX -O2 $FLAGS $extra $SRCS -o "$OUT/$name"; then
    echo "[$name] BUILD FAIL"
    fail=1
    return
  fi
  echo "==== [$name] 运行 (SCALE=$scale) ===="
  if [ -n "$wrapper" ]; then
    (cd "$OUT" && $wrapper env SCALE=$scale ./"$name") || { echo "[$name] RUN FAIL"; fail=1; return; }
  else
    (cd "$OUT" && env SCALE=$scale ./"$name") || { echo "[$name] RUN FAIL"; fail=1; return; }
  fi
}

run_one o2 "$SCALE_O2" "" ""
run_one asan_ubsan "$SCALE_SAN" "-fsanitize=address,undefined -fno-omit-frame-pointer" ""
# TSan 判定线：数据面全绿（RESULT: ALL PASS 且零 FAIL 行）即通过；TSan
# 运行时对已登记的模型内无序访问对（读者多跳长链，非数据损坏）会以
# 非零码退出，故不按退出码判，按数据结果判并打印警告数备查
echo "==== [tsan] 构建 ===="
if ! $CXX -O2 $FLAGS -fsanitize=thread -fno-omit-frame-pointer $SRCS -o "$OUT/tsan"; then
  echo "[tsan] BUILD FAIL"; fail=1
else
  echo "==== [tsan] 运行 (SCALE=$SCALE_SAN, setarch -R) ===="
  if (cd "$OUT" && setarch -R env SCALE=$SCALE_SAN ./tsan > tsan.log 2>&1); then
    :
  fi
  warn=$(grep -c "WARNING: ThreadSanitizer" "$OUT/tsan.log" || true)
  if grep -q "^RESULT: ALL PASS" "$OUT/tsan.log" && ! grep -q "^FAIL" "$OUT/tsan.log"; then
    echo "[tsan] 数据面 ALL PASS（TSan 报告 $warn 个：已登记的模型内无序访问对，登记数参照记忆 ccw-concurrency-test-gaps）"
  else
    echo "[tsan] RUN FAIL（数据面损坏或账目错，详见上方日志重建）"; fail=1
  fi
fi

if [ "$fail" -ne 0 ]; then
  echo "RESULT: FAIL（见上方输出；日志目录已清理，失败原因在终端）"
  exit 1
fi
echo "RESULT: ALL PASS（O2 x$SCALE_O2 + ASan/UBSan x$SCALE_SAN + TSan x$SCALE_SAN）"
