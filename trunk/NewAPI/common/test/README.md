# lbcommon 测试目录

## 构建

```sh
cd test && make          # 全部可编目标 → bin/
make qbuf_check          # 单编；make run-qbuf_check 小规模冒烟运行
make check-queue         # buf 队列一键回归（O2 全量 + ASan/UBSan + TSan，判定线见脚本头）
make check-qfix          # fixed 队列一键回归（O2 + TSan 多遍）
```

构建口径：g++ 直编单目标，不经 cmake——防 build/ 缓存指向旧树静默编旧码。

## 目录与内容

| 目录 | 文件 | 覆盖 |
|---|---|---|
| queue/ | qbuf_check.cpp | que_seq_buf / que_ccw_buf 全接口单线程（含 shm 挂接/参数负例/满环/复位）、四拓扑+广播完整性、多频率延时、并发写专项（延迟两步+静默收敛/同格竞逐/定长整除缝/变长高频跨缝/在途读者撕裂探针）、seq/ccw 同场景对比延时 |
| queue/ | qfix_check.cpp | que_seq_fixed / que_ccw_fixed 全接口+过对齐+精确满判+四拓扑+广播+延时 |
| queue/ | qf_manual.cpp | ccw_buf 手工重写期 7 疑点复现装置（历史） |
| queue/ | qf_fixed.cpp | fixed 队列冒烟（历史） |
| queue/ | run_qbuf_check.sh / run_qfix_tsan.sh | 一键回归脚本（含 TSan 判定线说明） |
| hash/ | ha_check / ha_bench | hashmap_alloc 功能 / 与 hashmap_expand 延时对比 |
| hash/ | hit_check / hu_check | 三哈希表只读迭代器 / insert_update |
| hash/ | hm_stress / hm_lockcmp / hm_syntax / ubm_bench | **待 hash_map_mth 重构入位后恢复编译**（头未入库）；ubm_bench 为 std::unordered_map 对照 |
| hash/archive/ | *.修复前.h | 修复前版本取证材料（对照用，勿删） |
| pool/ | pe_check / pf_check | pool_expand 功能验证（供给器 release 四参契约）/ pool_fixed 全接口+满空循环+多线程恰一次+shm 挂接/销毁/崩溃恢复/rebuild_free 对账（重构版接口重写） |
| vec/ | vec_check / vf_check | vec_fixed+vec_expand 全功能并发（shm 场景已按"写者 close＝销毁"裁定语义修正：恢复路径用崩溃模拟验证）/ vec_fixed 编译核验（无 main，`make syntax-vf`） |
| window/ | rwin_check | ring_window / ring_range_buf 全分支 |

## 待修登记

1. **hm_***（hash/）：依赖 hash_map_mth.h 尚未入库（待做项），入位后恢复编译；hash_map_mth_mutex.h 是 hm_lockcmp 的 sed 变体，archive/ 为修复前取证材料。

## 环境备注

- TSan 在 WSL2 默认 ASLR 下可能崩：脚本用 `setarch -R` 关地址随机化跑。
- 并发场景规模由环境变量 `SCALE` 缩放（默认 1.0；消毒剂下建议 0.2）。
- 队列专项的场景语义与判定线说明见 qbuf_check.cpp 文件头与各场景注释。
