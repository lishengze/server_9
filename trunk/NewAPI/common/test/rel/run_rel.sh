#!/bin/bash
# rel 家族统一跑批：默认 SCALE=1（全量）；目标名可作参数只跑其一
set -u
cd /home/baohe/src/common/test || exit 1
SC=${SCALE:-1}
TGTS=${*:-"rel_queue rel_vec rel_pool rel_hash rel_commit"}
fail=0
for t in $TGTS; do
  if [ ! -x "./bin/$t" ]; then
    echo "MISSING $t"
    fail=$((fail+1))
    continue
  fi
  st=$(date +%s)
  out=$(SCALE=$SC timeout 1800 "./bin/$t" 2>&1)
  rc=$?
  en=$(date +%s)
  echo "$out" | grep -E '^\[|^-|^RESULT|^FAIL' | sed "s/^/  [$t] /" | tail -40
  if [ $rc -ne 0 ]; then
    echo "TARGET FAIL $t rc=$rc ($((en-st))s)"
    fail=$((fail+1))
  else
    echo "TARGET OK   $t ($((en-st))s)"
  fi
done
echo "==== rel summary: fail=$fail ===="
exit $([ $fail -eq 0 ] && echo 0 || echo 1)
