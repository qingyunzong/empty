MongoDB 底层存储引擎 WiredTiger 为了在多线程高并发读写 B+树时避免给每个树节点加读写锁，采用风险指针（Hazard Pointer）保护内存页引用：读线程在下降至子页前先向全局风险指针表登记目标页地址并二次核对父页指针未被切换，后台淘汰线程（Eviction Server）则周期性按优先级遍历树收集候选页填入两级淘汰队列（普通队列与高优先级 Urgent Queue），只有在确认目标页无任何活跃风险指针、无未完成父子分裂依赖后，才执行脏页调和（Reconciliation，将内存更新链序列化为干净磁盘映像）并原子断开父页引用。请为事务 B+树存储引擎实现一套可嵌入的 C++17 风险指针页保护与分级淘汰调度库（无外部依赖，`-Wall -Wextra -Wconversion -Werror`）。需要实现：1）线程安全的风险指针注册表（支持每线程多个同时持有的 Hazard Pointer 槽位与原子状态校验），确保淘汰线程绝不会释放或替换正被任意读/写线程引用的内存页；2）实现基于脏字节占比、访问代际（Read Generation）与页大小的淘汰评分与双队列调度（Urgent 队列优先处理超长更新链或超高脏页），并在脏页占比突破 `eviction_dirty_trigger` / `eviction_dirty_target` 水位线时自动让应用写入线程协助分担淘汰工作（Application-Thread Eviction）；3）实现脏页调和与页分裂回写：当待淘汰页内存更新链超过页大小时自动分裂为多个磁盘页并原子更新父页索引数组，若遇到风险指针冲突则优雅放弃本页并回退状态。测试须构造多线程并发点查/范围扫、高频更新与强制低内存上限触发持续淘汰和分裂的场景，验证零悬空指针、零数据丢失以及脏页水位线受控。

---

## 实现说明（wtx 库）

### 结构

- `include/wtx/hazard.hpp` — 线程安全风险指针注册表：固定槽位数组 + 每线程 token 认领，RAII `Guard` 支持每线程同时持有多个槽位；`protect()` 使用 seq_cst 存储保证“先登记、后校验”顺序；淘汰侧通过 `is_hazardous[_except]` 扫描，退役对象只在无任何槽位引用后才真正释放。
- `include/wtx/page.hpp` — 页模型：叶子页 = 有序干净基镜像 + 无锁可见的内存更新链（`mod_mtx` 下追加、读侧免锁遍历）；`PageRef` 为父索引槽（原子页指针 + `kDisk/kMem/kEvicting/kDeleted` 状态机）；父索引为不可变 COW `IndexArray`，分裂时整体原子换出。
- `include/wtx/engine.hpp` — `Engine`：两级 B+树（根索引 → 叶子），点查/范围扫/插入/删除全程风险指针保护；页不在内存时透明从 `DiskManager`（模拟块设备）page-in。
- `include/wtx/reconcile.hpp` — 脏页调和：合并基镜像与更新链（含墓碑），序列化写盘；超过 `page_max_bytes` 时分裂为多页并原子发布新父索引（`root_.version` 递增作为父子分裂依赖校验）；风险指针冲突/锁竞争/父索引竞争均优雅放弃并回滚 `reconciling` 状态。
- `include/wtx/eviction.hpp` — 淘汰调度：评分 = 0.5·脏字节占比 + 0.3·访问代际陈旧度 + 0.2·页大小占比；超长更新链 / 超高脏页进入 Urgent 队列优先处理；脏字节突破 `eviction_dirty_trigger` 时写入线程通过 `assist()` 协助淘汰至 `eviction_dirty_target`。

### 关键并发协议

- 读/写线程：登记风险指针 → 重新校验 `ref->page` 未切换 → 才解引用；写线程在 `mod_mtx` 下二次校验 `reconciling` 标志，保证更新绝不会落在被换出的页上。
- 淘汰线程：候选仅持有 `shared_ptr<PageRef>`，执行时重新加载并登记页风险指针；干净页淘汰前在 `mod_mtx` 下确认无新更新并置 `reconciling`，再原子断开父引用；退役对象经退休列表延迟回收。

### 构建与测试

```sh
cmake -S . -B build && cmake --build build -j
cd build && ctest --output-on-failure
# 可选：-DWTX_ASAN=ON / -DWTX_TSAN=ON（ASan/TSan 下全部测试通过）
```

测试：`test_hazard`（注册表多槽位/并发可见性/槽位耗尽）、`test_reconcile`（分裂完整性/风险冲突回退/墓碑与磁盘往返）、`test_eviction`（评分排序/Urgent 分类/脏水位触发应用线程淘汰/淘汰后重载）、`test_stress`（4 写 + 4 读线程、256KB 缓存、持续淘汰与分裂后逐键校验零数据丢失、水位线受控）。
