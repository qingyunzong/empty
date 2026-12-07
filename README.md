多租户节点隔离运行时在多层嵌套 Linux User Namespace 与 Idmapped Mount 叠加挂载共享卷时，进程有效 UID/GID 与磁盘 Inode 属主之间须经过多次分段区间映射，若重叠校验、嵌套范围继承或无映射时的 `OVERFLOW_UID` 降级有误，就会导致跨租户越权读写。面向云原生隔离运行时核心，请用零外部依赖的 C++17 实现可嵌入的嵌套 User Namespace 映射表与 Idmapped Mount 凭据投影引擎。每级 `UserNamespace` 指向父级命名空间，维护 `uid_map` 与 `gid_map` 两个有序区间数组（最多 340 条 `(ns_id, lower_id, len)` 三元组，仅允许一次性写入不可覆写）：校验须拦截零长度、32 位无符号加法溢出、源或目标区间各自重叠、越出父空间已映射范围以及非特权用户未先写 `setgroups=deny` 就映射非自身 GID。双向转换 `from_kuid`/`make_kuid` 与 `from_kgid`/`make_kgid` 沿父链逐层二分折算，任一层无映射即返回无效并在展示时折叠为 `OVERFLOW_UID(65534)`。Idmapped Mount 按 Linux 5.12+ 语义绑定 `mount_userns` 与 `fs_userns`，完成 `inode_uid -> vfsuid` 双阶段投影与反向回写，并结合 POSIX DAC（`rwx` 与命名空间级 `CAP_DAC_OVERRIDE`）执行访问裁决。测试覆盖三层嵌套、溢出/重叠/`setgroups` 拒绝、65534 折叠及跨租户挂载访问裁决。

## 实现

零外部依赖的 header-only 引擎，仅使用 C++17 标准库：

- `include/usns/idmap.hpp` — 全部实现，可直接 `#include` 嵌入。
- `tests/test_idmap.cpp` — 零依赖自测框架（103 项断言）。

### UserNamespace

- 每级持有父指针；根命名空间是覆盖整个 32 位空间的隐式恒等映射。
- `uid_map`/`gid_map` 各维护两份有序区间数组（按 `ns_id` 与按 `lower_id`），
  双向查询均为 `O(log n)` 二分，最多 340 条，仅接受一次写入
  （重复写返回 `WriteError::AlreadyWritten`）。
- 写入校验：空表/零长度、`ns_id+len` 与 `lower_id+len` 的 uint32 溢出、
  源区间重叠、目标区间重叠、`lower_id` 越出父命名空间已映射范围
  （嵌套范围继承）、非特权创建者未先 `deny_setgroups()` 即映射非自身 GID，
  以及非特权用户只能映射自身单条 UID/GID。
- `make_kuid/make_kgid` 沿父链逐层把本地 ID 折算为内核 ID；
  `from_kuid/from_kgid` 自根向下反向折算。任一层缺失映射即返回无效
  `KUid/KGid`，其 `displayed()` 与流输出折叠为 `65534`，
  且与真实映射到 65534 的有效 ID 明确区分。

### IdmappedMount 与 DAC

- 绑定 `mount_userns` 与 `fs_userns`；两侧为同一命名空间时即非 idmapped
  恒等挂载。内核 ID（根命名空间 kuid）作为公共中间表示：
  `i_uid_to_vfsuid = mount_userns->from_kuid(inode_kuid)`，
  反向回写 `vfsuid_to_i_uid = fs_userns->from_kuid(mount_userns->make_kuid(...))`。
- `may_access()` 先把 inode 属主投影到挂载命名空间（无映射折叠 65534），
  再按 owner/group/other 的 `rwx` 位裁决；命名空间级
  `CAP_DAC_OVERRIDE` 全权放行，`CAP_DAC_READ_SEARCH` 仅放行读/执行，
  支持附加组。

## 构建与测试

```
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

或直接编译：

```
g++ -std=c++17 -Wall -Wextra -Wpedantic -Iinclude tests/test_idmap.cpp -o test_idmap
```
