PostgreSQL 为减少频繁更新非索引列带来的二级索引写放大，设计了堆内元组更新机制（Heap-Only Tuples, HOT）：当新旧版本落在同一数据页且未修改任何索引列时，新版本不写入二级索引，而是通过旧元组的 `t_ctid` 在页内串成 HOT 链，并在后续页面内裁剪（Page Pruning）时将根行指针（Line Pointer）改写为 `LP_REDIRECT` 以复用死元组空间。请为关系存储引擎实现一个可嵌入的 C++17 HOT 堆页管理与页内裁剪内核库（零第三方依赖，`-Wall -Wextra -Wconversion -Werror`）。核心机制包括：1）定长 8 KiB 槽位页（Slotted Page）布局与四种行指针状态（`LP_UNUSED`、`LP_NORMAL`、`LP_REDIRECT`、`LP_DEAD`）：实现普通更新、HOT 更新（置位旧元组 `HEAP_HOT_UPDATED` 与新元组 `HEAP_ONLY_TUPLE`）以及页内空间不足时退化为跨页普通更新；2）快照可见性遍历：通过二级索引定位到根 `ItemId` 时，若遇 `LP_REDIRECT` 自动跳转一跳，再沿 HOT 链遍历返回对当前事务快照（`xmin/xmax`）可见的唯一版本；3）安全页内裁剪（`heap_page_prune`）与碎片整理：给定全库最老活跃快照水位 `oldest_xmin`，精准识别 HOT 链中已不可见的死版本，将根行指针重定向至链上首个仍存活或最新有效元组，把中间死元组行指针回收为 `LP_UNUSED`（而仍有二级索引指向且整链全死的根指针则标为 `LP_DEAD` 待 VACUUM 清理索引后再释放），并紧缩页内元组空间而不破坏任何活跃 `OffsetNumber`。测试须覆盖多跳 HOT 链并发快照读取、`LP_REDIRECT` 跳转与链断裂检查、页内紧缩碎片复用以及 `LP_DEAD` 防悬空索引指针。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## 结构

- `include/hot/hot_page.h` — 公共 API：8 KiB 槽位页布局、`LP_UNUSED/LP_NORMAL/LP_REDIRECT/LP_DEAD` 行指针、`HEAP_HOT_UPDATED/HEAP_ONLY_TUPLE` 标志、快照与裁剪报告类型。
- `src/hot_page.cpp` — `HotPage` 实现：`Insert` / `Update`（HOT 或跨页退化）/ `Delete` / `GetVisible`（重定向一跳 + HOT 链快照遍历）/ `Prune`（页内裁剪 + 碎片紧缩）/ `RemoveDeadRoots`（VACUUM 释放 `LP_DEAD`）。
- `tests/hot_page_test.cpp` — 零依赖断言式测试：多跳 HOT 链并发快照读取、`LP_REDIRECT` 跳转、链断裂检测、页内紧缩与槽位复用、`LP_DEAD` 防悬空索引指针。
