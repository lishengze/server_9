// 文件：test/main.cpp
#include "lbtest.h"

int main() {
    // KNOWN-TODO: --filter=PAT argv 解析未实现（main.cpp 第 5 行注释承诺但未编码）。
    // 当前实现直接 RUN_ALL_TESTS()；如需过滤，需要解析 argv 并改造 lbtest_case 注册机制。
    return RUN_ALL_TESTS();
}