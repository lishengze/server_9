#!/usr/bin/env bash
# que_seq_fixed / que_ccw_fixed 定长队列一键回归：干净外部目录构建（防
# build/ 缓存指向旧树静默编旧码），两种变体——O2 常规规模全跑、TSan 小
# 规模重复跑（默认 20 遍，并发 bug 概率性，单遍通过说服力弱）。TSan 用
# halt_on_error=1 让首个数据竞争告警即失败（默认 TSan 告警不改退出码，
# grep 易漏）；WSL2 默认 ASLR 下 TSan 可能崩，用 setarch -R 关地址随机化
# 跑，失败再降级直跑一次。任一变体非零退出码即整体失败。
# 用法：bash build/run_qfix_tsan.sh [SCALE_O2=1.0] [SCALE_TSAN=0.3] [ITER=20]
#       CXX=g++-12 bash ... （指定编译器）
set -u
REPO=$(cd "$(dirname "$0")/../.. && pwd)
SRC="$REPO/test/queue/qfix_check.cpp"
OUT=$(mktemp -d /tmp/qfix_check.XXXXXX)
trap 'rm -rf "$OUT"' EXIT
SCALE_O2=${1:-1.0}
SCALE_TSAN=${2:-0.3}
ITER=${3:-20}
CXX=${CXX:-g++}

SRCS="$SRC $REPO/src/mutils.cpp $REPO/src/comm_errno.cpp"
FLAGS="-std=c++17 -g -Wall -Wextra -Wshadow -I$REPO/include -pthread"

fail=0

echo "==== [o2] 构建 ===="
if ! $CXX -O2 $FLAGS $SRCS -o "$OUT/qfix_o2"; then
  echo "[o2] BUILD FAIL"; exit 1
fi
echo "==== [o2] 运行 (SCALE=$SCALE_O2) ===="
(cd "$OUT" && env SCALE=$SCALE_O2 ./qfix_o2) || { echo "[o2] RUN FAIL"; fail=1; }

echo "==== [tsan] 构建 ===="
if ! $CXX -O1 -fsanitize=thread -fno-omit-frame-pointer $FLAGS $SRCS -o "$OUT/qfix_tsan"; then
  echo "[tsan] BUILD FAIL"; fail=1; exit 1
fi

run_tsan() { # $1=遍号 $2=包装器(可空)
  local n=$1 wrapper=$2
  echo "---- [tsan] 第 $n/$ITER 遍 (SCALE=$SCALE_TSAN) ----"
  if [ -n "$wrapper" ]; then
    (cd "$OUT" && $wrapper env SCALE=$SCALE_TSAN TSAN_OPTIONS="halt_on_error=1" ./qfix_tsan)
  else
    (cd "$OUT" && env SCALE=$SCALE_TSAN TSAN_OPTIONS="halt_on_error=1" ./qfix_tsan)
  fi
}

n_ok=0
for n in $(seq 1 "$ITER"); do
  if run_tsan "$n" "setarch $(uname -m) -R"; then
    n_ok=$((n_ok + 1))
  else
    # setarch 失败（老内核/容器无权限）降级直跑一遍再判
    echo "---- [tsan] 第 $n 遍 setarch 失败，降级直跑 ----"
    if run_tsan "$n" ""; then
      n_ok=$((n_ok + 1))
    else
      echo "[tsan] 第 $n 遍 FAIL"; fail=1
    fi
  fi
done
echo "==== [tsan] $n_ok/$ITER 遍通过 ===="

if [ "$fail" -eq 0 ]; then
  echo "RESULT: ALL PASS (o2 + tsan x $n_ok)"
else
  echo "RESULT: FAIL"
fi
exit "$fail"
