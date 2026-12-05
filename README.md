对象存储后端（Ceph BlueStore 架构）直接管理裸块设备上的空闲空间，在高碎片化场景下既要维持按大小/偏移双索引的 AVL 区段树低内存占用，又必须防止细碎区间撑爆树节点导致 OOM。请以 C++17 构建一个可嵌入存储引擎的混合区段分配器（Hybrid Extent Allocator）库，零第三方依赖且在 `-Wall -Wextra -Wconversion -Werror` 下无警告。需要实现：1）双索引空闲区段管理：主路径使用按偏移排序的合并树与按长度分桶的 AVL 树，所有分配与释放严格对齐 `min_alloc_size`（如 4 KiB），相邻释放区段自动向前/向后 coalescing 合并；2）高碎片化自动降级：当 AVL 树维护的空闲区段数超过 `max_avl_extents` 上限时，将小长度空闲碎片溢出迁移至按位图组织的 Btree/Bitmap 降级桶（Fallback Bitmap Allocator），后续分配优先在主树按 best-fit/first-fit 查找，不足时自动跨区段拼装并从降级桶补齐，当释放合并后总区段数回落至低水位时支持平滑回迁；3）两阶段延迟释放（Deferred Release）与事物回滚：允许调用方登记待释放区段集合但暂不向其他并发分配暴露，直到提交栅栏推进才真正合入空闲池，确保旧数据块在新元数据落盘前不会被覆写。单元测试需覆盖 64 位偏移大盘模拟、碎片阈值触发降级与回迁、跨多碎片拼装分配以及延迟释放未提交前绝不被复用。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

库目标为 `hybrid_allocator`（C++17，零第三方依赖），公开头文件位于 `include/hexalloc/`，编译选项 `-Wall -Wextra -Wconversion -Werror` 下无警告。

## 架构

- `ExtentSizeTree`（`avl_tree.h`）：按 `(length, offset)` 排序的 AVL 树，提供 best-fit 查询与最小/最大区段访问；配合 `std::map<offset, length>` 偏移索引构成双索引 AVL 区段池，释放时向前/向后 coalescing。
- `BitmapAllocator`（`bitmap_allocator.h`）：稀疏 Btree（`std::map`）组织的位图降级桶，按 chunk 索引键控，1 bit = 1 个 `min_alloc_size` 单元；64 位偏移大盘只为真正持有碎片的 chunk 付出内存。
- `HybridAllocator`（`hybrid_allocator.h`）：主路径 best-fit 单区段分配；不足时从 AVL 池按大到小跨区段拼装，再从位图桶补齐。AVL 区段数超过 `max_avl_extents` 时把最小区段溢出到位图桶；回落至 `low_watermark` 以下时平滑回迁。`deferred_free()` 登记待释放区段（对分配不可见），`commit()` 推进提交栅栏合入空闲池，`rollback()` 丢弃暂存集（区段保持已分配）。

## 使用示例

```cpp
hexalloc::AllocatorConfig config;
config.capacity = 1ULL << 40;   // 1 TiB 裸设备
config.min_alloc_size = 4096;
config.max_avl_extents = 1024;  // 超出后碎片降级到位图桶
hexalloc::HybridAllocator allocator(config);

hexalloc::ExtentVector extents;
if (allocator.allocate(1 << 20, extents)) {
  // 使用 extents（可能为跨碎片拼装的多个区段）
}
allocator.deferred_free(offset, length);  // 暂存，不可被复用
allocator.commit();                       // 元数据落盘后真正释放
```

分配器本身非线程安全，调用方（如 BlueStore 的 OSD 路径）需串行化访问。
