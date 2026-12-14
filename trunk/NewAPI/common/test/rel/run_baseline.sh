#!/bin/bash
# 基础功能用例统一跑批（不属 rel 家族：单线程/堆路径/既有 shm 单线程用例）
# 用法：bash rel/run_baseline.sh [SCALE]；默认 SCALE=0.3（同 make run-% 冒烟口径）
set -u
cd "$(dirname "$0")/.." || exit 1
SC=${1:-${SCALE:-0.3}}
export SCALE=$SC
TGTS="qbuf_check qfix_check qf_manual qf_fixed ha_check ha_bench hit_check hu_check pe_check pf_check vec_check rwin_check"
fail=0
for t in $TGTS; do
  if [ ! -x "./bin/$t" ]; then
    echo "MISSING $t"
    fail=$((fail+1))
    continue
  fi
  out=$(timeout 900 "./bin/$t" 2>&1)
  rc=$?
  if [ $rc -ne 0 ]; then
    echo "$out" | grep -E '^FAIL|^\[FAIL\]|Assertion|Segmentation' | head -20 | sed "s/^/  [$t] /"
    echo "TARGET FAIL $t rc=$rc"
    fail=$((fail+1))
  else
    echo "TARGET OK   $t"
  fi
done
echo "==== baseline summary (SCALE=$SC): fail=$fail ===="
exit $([ $fail -eq 0 ] && echo 0 || echo 1)
