# lbcommon 基础库测试统一构建入口
#
# 用法（在本目录执行）：
#   make                 编译全部可编目标 → bin/
#   make <name>          单编一个（如 make qbuf_check）
#   make run-<name>      编译并以小规模（SCALE=0.3）冒烟运行
#   make check-queue     队列 buf 系一键回归（O2+ASan/UBSan+TSan，见 queue/run_qbuf_check.sh）
#   make check-qfix      队列 fixed 系一键回归（O2+TSan×N，见 queue/run_qfix_tsan.sh）
#
# 目录：queue/=四队列（seq/ccw × buf/fixed）；hash/=哈希表；pool/=内存池；
#       vec/=数组容器；window/=环形窗口；bin/=编译产物（不入库）。
# 注意：hm_* 系（hash_map_mth）依赖尚未入库的头，等 hash_map_mth 重构入位后
#       恢复编译（见 hash/README 说明与 archive/ 取证材料）。
# 构建口径：直接 g++ 单目标编译，不经 cmake——避免 build/ 缓存指向旧树静默
# 编旧码的坑（见记忆 common-rebuild-build-trap）。

.DEFAULT_GOAL := all

CXX ?= g++
REPO := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
INC := -I$(REPO)/include
CXXFLAGS := -std=c++17 -O2 -g -Wall -Wextra -Wshadow $(INC)
LDFLAGS := -pthread -lrt
BIN := bin
LIB := $(REPO)/src

# hm_* 系（hash_map_mth）依赖尚未入库的头，待重构入位后恢复编译
READY := qbuf_check qfix_check qf_manual qf_fixed \
         ha_check ha_bench hit_check hu_check \
         pe_check pf_check vec_check rwin_check

$(BIN):
	mkdir -p $(BIN)

all: $(READY:%=$(BIN)/%)

# ---- 队列 ----
$(BIN)/qbuf_check: queue/qbuf_check.cpp $(LIB)/que_seq_buf.cpp $(LIB)/que_ccw_buf.cpp $(LIB)/mutils.cpp $(LIB)/comm_errno.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)
$(BIN)/qfix_check: queue/qfix_check.cpp $(LIB)/mutils.cpp $(LIB)/comm_errno.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)
$(BIN)/qf_manual: queue/qf_manual.cpp $(LIB)/que_seq_buf.cpp $(LIB)/que_ccw_buf.cpp $(LIB)/mutils.cpp $(LIB)/comm_errno.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)
$(BIN)/qf_fixed: queue/qf_fixed.cpp $(LIB)/que_seq_buf.cpp $(LIB)/que_ccw_buf.cpp $(LIB)/mutils.cpp $(LIB)/comm_errno.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

# ---- 哈希 ----
$(BIN)/ha_check: hash/ha_check.cpp $(LIB)/mutils.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)
$(BIN)/ha_bench: hash/ha_bench.cpp $(LIB)/mutils.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)
$(BIN)/hit_check: hash/hit_check.cpp $(LIB)/mutils.cpp $(LIB)/comm_errno.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)
$(BIN)/hu_check: hash/hu_check.cpp $(LIB)/mutils.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

# ---- 内存池 ----
$(BIN)/pe_check: pool/pe_check.cpp $(LIB)/mutils.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)
$(BIN)/pf_check: pool/pf_check.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)
# ---- 数组容器 ----
$(BIN)/vec_check: vec/vec_check.cpp $(LIB)/mutils.cpp $(LIB)/comm_errno.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)
# vf_check 是编译核验 TU（无 main，不链接）：语法级核验
syntax-vf:
	$(CXX) $(CXXFLAGS) -fsyntax-only vec/vf_check.cpp


# ---- 环形窗口 ----
$(BIN)/rwin_check: window/rwin_check.cpp $(LIB)/mutils.cpp $(LIB)/comm_errno.cpp | $(BIN)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

# ---- 运行 ----
run-%: $(BIN)/%
	SCALE=0.3 ./$<

check-queue:
	bash queue/run_qbuf_check.sh
check-qfix:
	bash queue/run_qfix_tsan.sh

clean:
	rm -rf $(BIN)

.PHONY: all clean run-% check-queue check-qfix $(READY)
