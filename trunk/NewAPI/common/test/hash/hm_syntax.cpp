// hash_map_mth 手工重构版编译取证 TU：显式实例化逼出全部成员
#include "hash_map_mth.h"
#include <cstdint>
#include <functional>

struct hm_h
{
    size_t operator()(lb_common::uint64 k) const noexcept { return std::hash<lb_common::uint64>{}(k); }
};

template class lb_common::hash_map_mth<64, lb_common::uint64, lb_common::uint64, hm_h>;
int main() { return 0; }
