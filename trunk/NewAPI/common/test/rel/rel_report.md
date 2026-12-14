# common 并发数据结构可靠性测试报告

> 范围：`que_seq_buf` / `que_ccw_buf` / `que_seq_fixed` / `que_ccw_fixed`、
> `vec_fixed` / `vec_expand`、`pool_fixed` / `pool_expand`、
> `hashmap_fixed` / `hashmap_expand` / `hashmap_alloc`
>
> 代码根：`C:\Users\baohe\Documents\src-new\common`（Linux 侧编译/运行副本 `/home/baohe/src/common`）
> 日期：2026-11-17

---

## 1. 结论摘要

### 1.1 现有测试是否需要补充——需要

原有 12 个目标（`qbuf_check`、`qfix_check`、`qf_manual`、`qf_fixed`、`ha_check`、
`ha_bench`、`hit_check`、`hu_check`、`pe_check`、`pf_check`、`vec_check`、
`rwin_check`）在**单线程功能、堆上并发、堆上多次扩展**三个方向上已经足够，
不需要重写。但按"多线程 × 共享内存 × 多次扩展 × 多圈回绕 × 崩溃恢复"的组合口径看，
有三个系统性缺口：

| 缺口 | 说明 | 影响 |
| --- | --- | --- |
| ① 共享内存 × 多线程 组合全缺 | 原有 shm 用例基本都是单线程挂接/读写；并发用例跑在堆上 | shm 段的原子操作/缓存行共享、跨进程可见性没有并发验证 |
| ② hashmap 的 shm 路径零覆盖 | `hashmap_fixed` / `hashmap_expand` 只有堆上用例 | 篮子页/kv 块的段内分配、恢复、并发都没有验证 |
| ③ `pool_expand` 的 shm 重启用例自身失效 | `test/pool/pe_check.cpp` 按"`close()` 后可继续用"写，而 shm 版 `close()` 是销毁式 | 用例实际没验到重启恢复，属测试缺陷 |

`hashmap_alloc` 文档明确不带 shm 版本，shm 轴对它不适用。

### 1.2 补充后的实测结论

新增 `test/rel/` 四个单翻译单元目标，覆盖上表三个缺口，并已全部跑通：

- `rel_queue`、`rel_vec`、`rel_pool`、`rel_hash` 在 `SCALE=1` / `0.2` / `0.3` 下均
  `RESULT: ALL PASS`；
- 基线 12 目标（`SCALE=0.3`）全部 OK，`make check-all` 汇总 `fail=0`；
- ASan+UBSan：四个目标在 `SCALE=0.3` 与 `SCALE=1` 均 0 报错；
- TSan：`rel_pool` / `rel_hash` 零告警，`rel_queue`（5 条）与 `rel_vec`（1 条）的告警
  全部落在项目已登记容忍的"模型内无序访问"（ccw 完成牌发布路径、
  `mem_rw_state` seqlock），数据面判定 `ALL PASS`。

### 1.3 过程中发现的一个库级缺陷（重点）

**多写者 ccw 队列在环持续饱和时，提交链可能永久不闭合，队列整体假死**
（数据未损坏、无丢失无重复，属存活性缺陷）。实测复现率约 1%~3%，
与环容量无关（512B / 2048B / 4096B / fixed 1024 槽均可复现）。
详见第 6 节，含现场快照、代码路径分析、复现方法和建议修法。

---

## 2. 新增测试资产

| 文件 | 作用 |
| --- | --- |
| `test/rel/rel_util.h` | 公共件：判定宏 `RCHECK`、可记账共享段（`arena`）、供给器、自描述消息 `msg_item`、跨进程共享段 `map_shared`、`free_guard` / `unmap_guard`、`seen_bits`（原子位图）、`stall_watch`（卡死探测） |
| `test/rel/rel_queue.cpp` | 四队列 × shm × 多线程 × 多圈（含 detach/重挂、跨进程） |
| `test/rel/rel_vec.cpp` | 两种 vec × shm × 多线程 × 多次块扩容 × 崩溃恢复 |
| `test/rel/rel_pool.cpp` | 两种 pool × shm × 多线程 × 多次块扩容 × 崩溃恢复 |
| `test/rel/rel_hash.cpp` | 三种 hashmap（`alloc` 只跑堆上）× shm × 多线程 × 跨进程 × 多次扩容 × 崩溃恢复 |
| `test/rel/run_rel.sh` | rel 家族统一跑批（`SCALE` 可控） |
| `test/rel/run_baseline.sh` | 原有 12 目标基线跑批（回归对照） |
| `test/Makefile` | 新增 `rel_%` 规则、`check-rel`、`check-all` |

段内存一律由 guard 托管（声明顺序早于挂在段上的容器），避免"先 munmap 后容器析构"
这类 ASan 抓不到的 UAF。崩溃恢复统一口径：**不 `new`/不 `delete`、不调 `close()`
（泄漏即崩溃现场），再新建实例挂回同一头部与账本**——因为 shm 版 `close()` 是销毁式的。

### 运行方式

```bash
cd test
SCALE=1 bash rel/run_rel.sh                 # 四个 rel 目标（默认 SCALE=1）
SCALE=0.3 bash rel/run_baseline.sh          # 原 12 目标回归
make check-all SCALE=0.3                    # 两者串联
SCALE=1 REL_SAT=1 ./bin/rel_queue           # 缺陷复现模式（见 6.4）
```

---

## 3. 覆盖矩阵

维度说明：`堆并发` = 堆上多线程；`shm` = 共享内存挂接；`shm×MT` = 共享段上的多线程；
`多圈/多次` = 环形队列回绕或动态结构多次扩容；`恢复` = 崩溃后重新挂接；
`跨进程` = 独立进程读同一段。

| 对象 | 单线程功能 | 堆并发 | shm | shm×MT | 多圈/多次 | 恢复 | 跨进程 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `que_seq_buf` | 原有 | 原有 | **新增** | **新增** 4W1R | **新增** ~127 圈 | 原有 | **新增** detach/重挂 |
| `que_ccw_buf` | 原有 | 原有 | **新增** | **新增** 4W2R | **新增** ~127 圈 | 原有 | **新增** detach/重挂 |
| `que_seq_fixed` | 原有 | 原有 | **新增** | **新增** 4W1R | **新增** ~20 圈 + 30 圈 wrap | 原有 | **新增** detach/重挂 |
| `que_ccw_fixed` | 原有 | 原有 | **新增** | **新增** 4W2R | **新增** ~20 圈 + 30 圈 wrap | 原有 | **新增** detach/重挂 |
| `vec_fixed` | 原有 | **新增** 4W2R | **新增** | **新增** 4W2R | 原有 | **新增** | — |
| `vec_expand` | 原有 | **新增** 4W2R | **新增** | **新增** 4W2R | **新增** 10 次块扩容 | **新增** | — |
| `pool_fixed` | 原有 | **新增** 4T | **新增** | **新增** 4T 抢满/换手 | 原有 | **新增** | — |
| `pool_expand` | 原有 | **新增** 4T | **新增**（修复） | **新增** 4T | **新增** 13 块扩容 | **新增**（修复） | — |
| `hashmap_fixed` | 原有 | **新增** 4T | **新增** | **新增** 1W+3T | 原有 | **新增** | **新增** fork 读者 |
| `hashmap_expand` | 原有 | **新增** 4T | **新增** | **新增** 4T | **新增** 4 页/72 块 | **新增** | — |
| `hashmap_alloc` | 原有 | **新增** 4T | 不适用（文档无 shm） | — | 原有 | — | — |

设计要点（对应任务要求）：

1. **必须测多线程**：所有容器都有并发场景，写侧 4T/4W，读侧 1~2 线程（读校验并发一致性，
   不是只挂在写者身上）。
2. **必须测共享内存**：容器一律挂在手工 `arena` 切出的段上，运行中 detach 再重挂续读。
3. **必须测多次扩展**：`vec_expand` 10 次块扩容、`pool_expand` 13 块、`hashmap_expand`
   篮子页 4 页 + kv 块 72 块并在恢复期再触发一次换页。
4. **队列必须多圈 wrap**：`buf` 按累计字节数 / 环容量算圈数（~85 / ~127 圈），
   `fixed` 按项数算圈数（~20 圈），另有独立 wrap 场景固定跑 30 圈。
5. 小 `SCALE` 下用"至少 20 圈"兜底，避免圈数随规模缩小而失真。

---

## 4. 补充用例与实测数据（`SCALE=1`）

### 4.1 `rel_queue`（shm × MT × 多圈，总耗时约 0.4s）

```
[seq_buf-wrap-shm]   ok: 2000 items / ~85 laps on shm
[ccw_buf-wrap-shm]   ok: 2000 items / ~100 laps on shm
[seq_fixed-wrap-shm] ok: 30 laps x 64 items on shm
[ccw_fixed-wrap-shm] ok: 30 laps x 64 items on shm
[seq_buf-shm-4W1R]   ok: 4 writers x 1500, 1 reader(s), cap=4096, ~127 laps, seq-shm
[ccw_buf-shm-4W2R]   ok: 4 writers x 1500, 2 reader(s), cap=4096, ~127 laps, ccw-shm
[seq_buf-detach-shm] detach/reattach ok: 50 items preserved in shm
[ccw_buf-detach-shm] detach/reattach ok: 50 items preserved in shm
[seq_fixed-shm-4W1R] ok: 4 writers x 5120, 1 reader(s), cap=1024, ~20 laps, fixed-shm
[ccw_fixed-shm-4W2R] ok: 4 writers x 5120, 2 reader(s), cap=1024, ~20 laps, fixed-shm
RESULT: ALL PASS
```

校验口径：每条消息自带 `wrid/seq/len` 与逐字节派生内容，读者校验内容后按
`(wrid, seq)` 记入每写者独立位图，终局断言**每条恰出现一次**（既查撕裂，也查丢失/重复），
并断言同一写者的序号自身单调。

### 4.2 `rel_vec`（shm × MT × 多次扩容 × 恢复，约 0.02s）

```
[vf-shm-4W2R]        ok: 3200 appends, 64079 concurrent reads verified, cap=4000
[vf-shm-slot-hammer] ok: 10964 consistent reads on one slot
[vf-shm-recover]     ok: 3200 slots survived crash-restart
[ve-shm-4W2R-grow]   ok: 2400 appends, 10 block allocations (>=6 growths), cap=4096, 77653 reads
[ve-shm-recover]     ok: 2400 slots survived, 300 more appended, cap=4096
RESULT: ALL PASS
```

`slot-hammer` 专打"同一槽位边写边读"：读者必须每次都读到**某个完整版本**（旧值或新值），
不允许出现新旧混合的半更新值。

### 4.3 `rel_pool`（shm × MT × 多次扩容 × 恢复，约 0.04s）

```
[pf-shm-4T-fulltake] ok: 40 rounds x 96 slots, no double-issue
[pf-shm-4T-churn]    ok: 4000 ops/thread, converged free_num=96
[pf-shm-recover]     ok: 24 held slots survived crash-restart
[pe-shm-4T-grow]     ok: 96 held slots, 13 blocks allocated (>=8), used_block_num=13
[pe-shm-recover]     ok: 13 blocks / 96 held slots survived crash-restart
RESULT: ALL PASS
```

`fulltake` 是双向占位一致性：4 线程反复抢满 96 槽，断言**同一槽不会被同时发两次**；
`churn` 是长跑后账本收敛（`free_num` 回到满值）。

### 4.4 `rel_hash`（shm × MT × 跨进程 × 多次扩容 × 恢复，约 0.07s）

```
[hf-shm-mt-xproc]  ok: 1 writer + 3 threads + 1 forked reader, 1937 reads, size=2400
[hf-shm-recover]   ok: 2400 slots survived crash-restart, +200 inserts
[he-shm-4T-grow]   ok: 6000 keys, num=4000, basket pages alloc=4, kv blocks alloc=72,
                      live kv blocks=63, 3833 concurrent reads
[he-shm-recover]   ok: 4000 keys / 63 kv blocks survived, +97 inserts (pages 4 -> 5), -48 erases
[ha-heap-4T] round 0..2 ok: keys [0,3200)/[3200,6400)/[6400,9600) 各 3000~69000 次并发读
[ha-heap-drain]    ok: 9600 keys inserted/verified then drained
RESULT: ALL PASS
```

`hashmap_fixed` 的跨进程场景是 fork 一个子进程做读者，父进程 1 写者 + 3 线程写读混合，
验证 `mmap(MAP_SHARED|MAP_ANONYMOUS)` 段上"发布后的目录页/桶对另一进程可见"。
`hashmap_expand` 的恢复场景刻意在**换页之后**再插入/删除，确保恢复后的目录索引仍然正确。
`hashmap_alloc` 按文档无 shm，只做堆上三段式（插入/并发读/清空）验证。

---

## 5. 过程中修复的既有测试缺陷

补充过程中，新用例把几个"老用例自己有问题"的点暴露了出来，已一并修掉。这些修复不影响
库代码，只让用例真正验到它声称要验的东西。

| # | 位置 | 现象 | 根因 | 修法 |
| --- | --- | --- | --- | --- |
| 1 | `test/pool/pe_check.cpp` | 共享内存"重启恢复"用例形同虚设 | shm 版 `close()` 是**销毁式**的，用例按"`close()` 后再 init 续用"写 | 改为崩溃口径：不 `close()`（泄漏即现场），新建实例挂回同一头部与账本；T1–T9 全绿 |
| 2 | `test/queue/qf_fixed.cpp` | 用例挂死 | 用例自身把队列写满后，等待条件不具备退出能力（写侧自旋无读者/无超时） | 修正等待/消费逻辑后重编译，5 条场景全 PASS |
| 3 | `test/rel/rel_queue.cpp` | ASan 报 heap-use-after-free | 段内存手工 `free` 早于容器析构（容器析构时还在碰段内头部） | 段内存改由 `free_guard` 托管，声明位置早于容器 |
| 4 | `test/rel/rel_hash.cpp`（`he-shm-recover`） | 断言在 `SCALE=1` 偶发失败 | 换页阈值的固定期望值写死（"链数×2 ≥ 掩码"只随位数翻倍、不随 `SCALE` 缩放） | 改为"循环插入直到观测到换页"的自适应断言 |
| 5 | `test/rel/rel_util.h` | 多读者共用位图丢记录；`arena` 账本竞态 | `seen_bits` 用普通位置自增；`arena::cut` 的 `vector::push_back` 被 4 个写者并发调用 | `seen_bits` 改原子交换 + 原子计数；`arena` 的 `cut/give_back/mark_use/live_num/last_live` 加 `std::mutex` |

另外一处"用例逻辑加固"：`rel_queue` 的读者退出条件原本用 `get_used()==0` 判空，
而 ccw 允许"提交链残值"（`wrpos` 越过 `wrcmt` 的历史项），账面值可能长期不为 0，
读者会空转。现改为**写者全退后连续 8 次取不到即退出**，与项目既有
`qbuf_check` / `qfix_check` 的读者退出口径一致。

---

## 6. 重点发现：ccw 多写者饱和时提交链不闭合导致假死

> 结论性质：**库级存活性缺陷（liveness bug）**。数据面未受损——已读条目内容全部正确、
> 每条恰一次、无撕裂无重复。触发后进程内所有写者与读者都在自旋，只能靠外部超时或重启恢复。

### 6.1 现场

用 `stall_watch`（15s 无进展即打印现场并退出）抓到的最小现场（`ccw_fixed`，4 写 2 读，cap=1024）：

```
[STALL] ccw_fixed-shm-4W2R: 15 秒无进展 (progress=15976)
  [dump] writes=8500 reads=7476 used=1024 free=0 wrpos=7477 rdpos=7477
```

按 getter 语义解读（`get_write_pos()` 返回 `wrcmt`，`get_read_pos()` 返回 `rdcmt`，
`get_used() = max(wrcmt, wrpos) - rdcmt`）：

- `wrcmt == rdcmt == 7477`：写提交前沿与读提交水位**都是 7477**；
- `used == 1024 == cap`、`free == 0`：环被占满；
- 由此 `wrpos == 8500 == wrcmt + cap`。

即：**整环 1024 个槽位全是"已发布但未提交"的项**。此时

- 读者：`pop_mth` 的首个判断是 `wrcmt <= rdpos` → 恒返回 0，永远读不到；
- 写者：`write_get_mth` 的满判据 `wr - rdcmt > mask` 成立 → 恒返回 0，写不进；
- 双方都在 `sched_yield()` 自旋，进度永久为 0。

（`ccw_buf` 变长版是同一现象：`pop_mth` 经 `read_get` 判 `rd >= wr`（`wr` 即 `wrcmt`）
返回 0，写侧满判据同样是 `wr + tlen - rdcmt > mask - 9`，且占位同样在 `wlock` 临界区里
"复核 + 清牌 + 推进"，机理与下面完全一致。）

### 6.2 代码路径分析

以 `include/que_ccw_fixed.h` 为准：

1. 占位：`write_get_mth` 的满判据用的是**已读水位** `rdcmt`——
   `wr - atomic_load64(&head->rdcmt) > mask` 即判满。也就是说 `wrpos` 允许推进到
   `rdcmt + cap`，而这个位置已经可以踩到"提交前沿 `wrcmt` 之前、但读侧还没法推进"的格子。
2. 提交：`write_mth` 先 `atomic_store64(&thead->seq, getpos)` 发布完成牌，再
   `check_write_cmt(getpos)`；后者只在**自己正好在提交前沿**（`wrcmt == getpos`）时
   `sweep_chain` 收链，前面有洞就自旋，预算 `CCW_FAST_SPIN_COUNT` 轮用尽即**直接返回**
   （头文件注释："走得早的项留在带上，由在填的前任收尾扫链（或后到的提交者）发布"）。
3. 失效点：一旦某一轮里所有写者的预算都在"前面有洞"时耗光，**没有任何写者再以
   `wrcmt` 为起点扫链**——后来的写者拿到的位置恒大于 `wrcmt`，永远不满足
   `wrcmt == getpos`。链就停在旧前沿。
4. 致命一击：此时新写者仍可占位（满判据看的是 `rdcmt`），而占位会"清零完成牌"。
   由于 `wrpos` 已经等于 `rdcmt + cap`，新写者的物理格恰好是旧前沿那条项所在的格子，
   **旧前沿的 `seq` 被抹掉**，从此连扫链也认不出它 → 永久不可提交。
5. 结果：`wrcmt` 卡死 → 环满 → 双向假死。

单写者不会中：前沿永远是自己的位置，`check_write_cmt` 每次都真的扫链。
读者路径无关：这里 `rdcmt` 停住是被 `wrcmt` 卡住，不是读者的问题。

### 6.3 实测复现率

| 场景 | 容量 | 轮次 | 假死 |
| --- | --- | --- | --- |
| `ccw_buf` 4W2R | 512 B | 40 | 2 |
| `ccw_fixed` 4W2R | 64 槽 | 60 | 1 |
| `ccw_fixed` 4W2R | 256 槽 | 80 | 1 |
| `ccw_buf` 4W2R | 2048 B | 100 | 1 |
| `ccw_buf`/`ccw_fixed` 4W2R | 4096 B / 1024 槽 | 100 | 2 |
| `ccw_fixed` 8W2R + 不让位 | 1024 槽 | 30 | 1 |
| `seq_buf` / `seq_fixed` 同参数（对照） | 同上 | 300+ | **0** |

总观感：约 **1%~3%**，与环容量无关（容量只决定多久填满），只与"是否持续饱和"相关；
`seq` 系队列同参数零复现，与"只有 ccw 有提交链"的判断一致。

### 6.4 如何复现

```bash
cd test
# 默认（写者每 128 条让出 20us）：约 1% 概率触发，15s 内报错带现场
for i in $(seq 1 100); do SCALE=1 timeout 60 ./bin/rel_queue || break; done

# 持续饱和模式 + 8 写者（复现率最高，约 3%）
for i in $(seq 1 30); do SCALE=1 REL_SAT=1 timeout 60 ./bin/rel_queue || break; done
```

`stall_watch` 保证触发时**快速失败并打印现场**，不会静默挂死吞掉日志。

### 6.5 建议修法（库侧）

任选其一即可闭合提交链，推荐第 1 条（最小改动、语义最稳）：

1. **满判据改用提交前沿**：`write_get_mth` 用 `wr - wrcmt > mask` 判满。这样新写者
   绝不会踩到 `[wrcmt, wrpos)` 里未提交项的物理格，`seq` 不会被抹，链迟早被前沿持有者
   或后来的提交者收掉。
2. **失败路径补扫链**：`write_mth` 在"环满"分支上先调一次 `sweep_chain(wrcmt)`（不受
   `getpos` 限制），收掉已发布的连续前缀再返回 0。
3. **占位不清牌改代际**：完成牌改成 `(位置, 代际)` 双字，占位只换代际不清位置，
   让旧前沿仍可被识别提交（改动最大，但可保持容量用满）。

测试侧已按"契约不变"的方式保留场景：默认跑批仍是 4W2R 真实并发（该缺陷会被如实报出），
另提供 `REL_SAT=1` 做定向复现。**在库修好之前，`rel_queue` 约 1% 概率报
`[STALL]` 属真信号，不应被当成测试抖动忽略。**

---

## 7. Sanitizer 复核

编译口径：`-std=c++11 -O1 -g -Wall -Wextra -Wshadow -I include -pthread -lrt`，
链接 `src/*.cpp`。ASan+UBSan（`-fsanitize=address,undefined -fno-sanitize-recover=undefined`）、
TSan（`-fsanitize=thread`，需 `setarch -R` 关 ASLR，否则报
`FATAL: ThreadSanitizer: unexpected memory mapping`）。

| 目标 | ASan+UBSan `SCALE=0.3` | ASan+UBSan `SCALE=1` | TSan `SCALE=0.3` |
| --- | --- | --- | --- |
| `rel_queue` | OK | OK | 5 告警 / 数据面 ALL PASS |
| `rel_vec` | OK | OK | 1 告警 / 数据面 ALL PASS |
| `rel_pool` | OK | OK | 0 告警 / 数据面 ALL PASS |
| `rel_hash` | OK | OK | 0 告警 / 数据面 ALL PASS |

TSan 告警归属（沿用项目既有判定口径，见 `test/queue/run_qbuf_check.sh`）：

- `rel_queue` 5 条：全部落在 `src/que_ccw_buf.cpp` 的 `write_get_mth` / `write_mth`
  完成牌发布路径（`seq` 的 release 发布与载荷 `memcpy` 之间的模型内交错）——已登记容忍类。
- `rel_vec` 1 条：`include/mem_rw_state.h:381` 的 `write_mth`，即 `vec` 的 seqlock 写路径
  ——已登记容忍类。
- 测试自身的告警为 0（`arena` 加锁后，`rel_hash` 由 4 条降为 0）。

ASan 抓到的两处真问题（已修）：`rel_queue` 的段内存 free 顺序（heap-use-after-free）、
`rel_hash` 恢复场景的换页断言。ASan 抓不到 munmap 后的 UAF（映射已解除，访问不进
redzone），所以段内存一律走 guard——这也是本次把手工 `unmap` 全部改成
`unmap_guard` / `free_guard` 的原因。

---

## 8. 残留风险与未覆盖项

1. **ccw 提交链假死未修**（第 6 节）：这是本次最重要的一条。修好之前，任何多写者
   ccw 用法在环被写满时都有约 1%~3% 的死锁风险；单写者与 `seq` 系不受影响。
2. **`hashmap_expand` 换页期的一致性边界**：换页瞬间读者可能命中旧目录页（读到的条目
   仍完整，只是看不到新页里的键）。这是设计上的"最终一致"窗口，用例只断言"不出现
   半更新值"，未断言"换页瞬间即可见"。
3. **fork + shm 场景未跑 TSan**：TSan 对 `fork` 与跨进程 `mmap(MAP_SHARED)` 没有模型，
   `rel_hash` 的 `hf-shm-mt-xproc` 只在普通构建与 ASan 下验证。
4. **段空间不足路径未覆盖**：所有用例的段都是"够用"的，供给器返回 NULL 时的容器降级
   行为（如 `vec_expand` 扩容失败、`hashmap_expand` 分配篮子页失败）没有专项用例。
5. **未纳入范围**：`test/hash/hm_lockcmp.cpp`、`hm_stress.cpp`、`hm_syntax.cpp`
   依赖未入库的 `hash_map_mth.h`，无法编译；`test/hash/archive/*修复前*.h` 为历史对照件，
   保持原样。
6. **`SCALE` 可调**：本报告数据为 `SCALE=1`（`rel_hash` 9600 键、`rel_vec` 2400 追加 /
   10 次块扩容、`rel_pool` 96 槽 13 块、`rel_queue` 4×1500 或 4×5120 条 / ~20~127 圈）。
   小规模只缩短时长，不改变断言口径。

---

## 9. 一句话总结

原有测试在单线程/堆并发/堆上扩展三块是够的；补齐了**"共享内存 × 多线程"、"hashmap 的
shm 路径"、"多次扩容 + 多圈回绕 + 崩溃恢复"**三个系统性缺口（新增 `test/rel/` 四个目标，
全部通过），并顺手修掉 5 处既有用例缺陷；过程中通过 `stall_watch` 定位到一个**真缺陷**：
多写者 ccw 队列在环饱和时提交链不闭合导致永久假死（约 1%~3%，可复现、有现场、有建议修法）。

---

## 10. 后续（2026-11-18）

第 6 节登记的 ccw 提交链缺陷已被进一步定位为**必现**（不再是 1%~3% 的概率现象）：
可变长 ccw 的跨缝缝尾位置永远不会再成为任何写者的 `getpos`，`check_write_cmt` 的
`p == wr` 分支因此永不成立，**单写单读首圈跨缝即永久假死**；fixed 版同构，表现为链尾静默丢失。
新增的最小回归目标 `test/rel/rel_commit.cpp` 可在 10 秒内稳定复现，逐场景 fork 隔离。
完整数据、根因代码定位与建议修法见 [docs/test_report_20261118.md](../../docs/test_report_20261118.md)。
