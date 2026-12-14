#!/bin/bash
# D2 修复后自动验证：dbg 取证装置 + 队列功能件 + rel 可靠性套件
# 用法：bash test/queue/run_d2_verify.sh [stage]
#   stage = dbg | func | rel | all(默认)
set -u
cd /home/baohe/src/common || exit 1
STAGE="${1:-all}"

hr() { echo "------------------------------------------------------------"; }

# ---------------------------------------------------------------- dbg 装置
if [ "$STAGE" = dbg ] || [ "$STAGE" = all ]; then
  hr
  echo "[A] 构建 dbg_ccw_fixed"
  g++ -std=c++17 -O2 -g -Iinclude test/queue/dbg_ccw_fixed.cpp \
      src/mutils.cpp src/comm_errno.cpp -o /tmp/dbg_fix -pthread || exit 1
  echo "built"

  echo "[A1] 4W x 1200, cap8192, 10 轮"
  for i in $(seq 1 10); do /tmp/dbg_fix 4 1200 8192 3 > /tmp/v4_$i.txt 2>&1; done
  echo -n "STUCK 次数(应=0): "
  grep -c STUCK /tmp/v4_*.txt | awk -F: '{s+=$2} END {print s+0}'
  echo -n "OK 次数(应=10): "
  grep -lc OK /tmp/v4_*.txt | wc -l

  echo "[A2] 2W x 2400, cap8192, 5 轮"
  for i in $(seq 1 5); do /tmp/dbg_fix 2 2400 8192 3 > /tmp/v2_$i.txt 2>&1; done
  echo -n "STUCK 次数(应=0): "
  grep -c STUCK /tmp/v2_*.txt | awk -F: '{s+=$2} END {print s+0}'

  echo "[A3] 4W x 4000, cap64（多圈回绕 + 深坑）, 5 轮"
  for i in $(seq 1 5); do /tmp/dbg_fix 4 4000 64 6 > /tmp/v64_$i.txt 2>&1; done
  echo -n "STUCK 次数(应=0): "
  grep -c STUCK /tmp/v64_*.txt | awk -F: '{s+=$2} END {print s+0}'
  echo -n "完成轮数(read 达 16000): "
  grep -c "read=16000" /tmp/v64_*.txt | awk -F: '{s+=$2} END {print s+0}'
fi

# ---------------------------------------------------------------- 功能件
if [ "$STAGE" = func ] || [ "$STAGE" = all ]; then
  hr
  echo "[B] qfix_check（定长队列功能 + 并发拓扑）"
  timeout 900 ./test/bin/qfix_check > /tmp/qfix.log 2>&1
  echo "exit=$?"
  grep -c "^FAIL" /tmp/qfix.log
  tail -4 /tmp/qfix.log

  echo "[C] qbuf_check（变长队列功能 + 并发拓扑）"
  timeout 900 ./test/bin/qbuf_check > /tmp/qbuf.log 2>&1
  echo "exit=$?"
  grep -c "^FAIL" /tmp/qbuf.log
  tail -4 /tmp/qbuf.log

  echo "[D] qf_manual / qf_fixed 专项"
  timeout 300 ./test/bin/qf_manual > /tmp/qfm.log 2>&1
  echo "qf_manual exit=$?"
  grep -c "^FAIL" /tmp/qfm.log
  timeout 300 ./test/bin/qf_fixed > /tmp/qff.log 2>&1
  echo "qf_fixed exit=$?"
  grep -c "^FAIL" /tmp/qff.log
fi

# ---------------------------------------------------------------- rel 套件
if [ "$STAGE" = rel ] || [ "$STAGE" = all ]; then
  hr
  echo "[E] rel 可靠性套件 SCALE=1"
  SCALE=1 timeout 1800 bash test/rel/run_rel.sh > /tmp/rel.log 2>&1
  echo "exit=$?"
  grep -E "PASS|FAIL|OK" /tmp/rel.log | tail -40
fi

hr
echo "DONE"
