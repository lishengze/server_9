// vec_fixed.h / mem_rw_state.h 编译核验用临时翻译单元（核验完可删）：
// 显式实例化逼出全部非模板成员；update/update_mth 是成员模板，
// 显式实例化不覆盖，须实际调用逼出编译
#include "vec_fixed.h"
#include "mem_rw_state.h"

namespace lb_common
{
template class vec_fixed<int64>;
template class mem_rw_state<int64>;

// 成员模板（update/update_mth）的编译核验：本函数自身非模板，函数体
// 总被完整语义分析，其中的 update 调用随实参 lambda 类型一并实例化——
// 这正是显式实例化覆盖不到、必须实际调用才逼得出编译的部分
inline void vf_touch_update()
{
  vec_fixed<int64> vec;
  (void)vec.init(4);
  (void)vec.is_inited();
  int32 pos = 0;
  (void)vec.push_back((int64)1, pos);
  (void)vec.update(pos, [](int64 &d) { d += 1; });
  (void)vec.update_mth(pos, [](int64 &d) { d += 2; });
  mem_rw_state<int64> cell;
  (void)cell.write((int64)1);
  (void)cell.update([](int64 &d) { d += 3; });
  (void)cell.update_mth([](int64 &d) { d += 4; });
  vec.close();
}
} // namespace lb_common
