# dRAID C++17 布局映射与并行重建库

一个可嵌入的 C++17 `dRAID(D, P, S, C)` 实现，只依赖 C++ 标准库。它包含确定性去集群化置换、逻辑/物理双向映射、`GF(2^8)` RAIDZ-P（`P=1,2,3`）编解码、分布式热备接管和多线程顺序重建引擎。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

所有库和测试目标均使用：

```text
-Wall -Wextra -Wconversion -Werror
```

也可以直接编译测试：

```bash
g++ -std=c++17 -O2 -Wall -Wextra -Wconversion -Werror \
  -Iinclude src/draid.cpp tests/draid_tests.cpp -pthread \
  -o draid_tests
./draid_tests
```

## 布局模型

配置参数：

- `D`：每个逻辑条带组的数据列数。
- `P`：校验列数，支持 `1、2、3`。
- `S`：每行内的分布式热备槽数；故障接管要求 `S >= 1`，`S=0` 仍可用于纯去集群化映射。
- `C`：物理盘数量，要求 `D + P + S <= C`。
- `chunk_bytes`：每个逻辑列切片和物理切片的字节数。
- `stripe_count`：逻辑条带行数；默认取 `C * 32`。
- `seed`：确定性伪随机置换种子。

生成器先用 `SplitMix64` 驱动 Fisher–Yates 得到固定基础环 `base_ring[p] -> disk_id`，然后对第 `r` 行的第 `k` 个槽位使用环形旋转：

```text
disk(r, k) = base_ring[(r mod C + k) mod C]
```

槽位顺序为 `D` 个数据槽、`P` 个校验槽、`S` 个热备槽。因为一行使用 `W = D + P + S <= C` 个不同环位置，所以同一逻辑条带组的 `D+P` 个有效槽位一定落在不同物理盘。

在一个长度为 `C` 的环形周期内，每个固定逻辑槽位都会遍历全部物理盘。因此每张物理盘恰好承载：

- `D` 个数据切片；
- `P` 个校验切片；
- `S` 个热备切片。

当 `stripe_count` 是 `C` 的倍数时，整个配置卷的三类负载也严格相等。

逻辑地址按连续数据列组织：

```text
logical_chunk = logical_offset / chunk_bytes
row           = logical_chunk / D
data_column   = logical_chunk mod D
```

物理盘上的切片按行出现顺序编号。库通过每个盘的环形残差有序表计算 `(disk, row, slot) -> slice_index`，并可由 `(disk, slice_index)` 反查 `(row, slot, role)`，因此映射是双向的。

## GF(2^8) 校验

域使用既约多项式 `0x11D`，生成元为 `2`（阶为 255）。三个校验方程为：

```text
P = XOR_i d_i
Q = XOR_i alpha^(i)   * d_i
R = XOR_i alpha^(2i)  * d_i
```

`P=1` 时只使用 `P` 的 XOR；`P=2` 使用 `P/Q`；`P=3` 使用 `P/Q/R`。重建时构造 `P x (D+P)` 校验矩阵，对每个字节做 GF(2^8) 高斯消元，可恢复任意不超过 `P` 个缺失槽，包括数据槽或校验槽。

变长写入在卷层按 chunk 边界拆分；未写入的 chunk 以零初始化并通过读改写保留已有内容，校验只覆盖 `D+P` 个有效槽，不会写入 `S` 个分布式热备槽。

## 故障接管与重建

`RebuildEngine::fail_disk(disk_id)` 将盘标记为离线并通知后端。对每个受损行：

1. 找出基础映射落在故障盘上的有效逻辑槽。
2. 在同一行的 `S` 个热备槽中选择其基础物理盘仍存活且未被占用的槽。
3. 从所有存活有效槽读取数据，用 RAIDZ-P 解码缺失切片。
4. 将重建结果写入对应热备槽的规范物理切片，并在 `TakeoverMap` 中记录逻辑槽到热备槽的重映射。
5. 客户端后续读写通过 `TakeoverMap` 透明访问接管位置。

引擎按物理盘 ID 升序扫描故障盘及其切片序号，收集受损行，再由 worker 线程池并行处理不同条带行。重建期间再次调用 `fail_disk` 会递增故障代次；当前扫描结束后自动执行新一轮全量修复，使先前已修复但受到新故障影响的行重新按最终故障集恢复。单行读取或写入遇到并发故障盘时会用最新故障集重试。

多盘同时故障时，布局层总能把不超过 `S` 个故障盘在某行占用的有效切片分配到足够的存活热备槽；全卷逐字节恢复还要求该行缺失的有效槽数量不超过 `P`。测试中的双盘场景使用 `P=2` 或 `P=3`，并满足 `S >= 2`。

## 嵌入使用

```cpp
#include <draid/draid.hpp>

int main() {
    draid::Config config;
    config.data_columns = 8;
    config.parity_columns = 2;
    config.spare_columns = 2;
    config.disk_count = 16;
    config.chunk_bytes = 64 * 1024;
    config.stripe_count = 16 * 64;

    draid::DraidVolume volume(config); // 使用内置内存盘后端

    std::vector<std::uint8_t> data(volume.logical_capacity());
    volume.write_logical(0, data.data(), data.size());

    volume.fail_disk(3);
    draid::RebuildReport report = volume.rebuild(4);

    std::vector<std::uint8_t> restored(data.size());
    volume.read_logical(0, restored.data(), restored.size());
    return report.ok ? 0 : 1;
}
```

需要接入真实块设备时，实现 `draid::ISliceBackend` 的 `read/write/is_failed/fail_disk`，并把自定义后端传给 `DraidVolume` 构造函数。

## 测试覆盖

`tests/draid_tests.cpp` 包含：

- 8 组不同 `(D,P,S,C)` 的同行无同盘冲突、置换确定性和数据/校验/热备严格均衡。
- 全部 `(row, slot)` 到物理切片的唯一性与正反映射。
- `P=1,2,3`、多种 `D` 下所有不超过 `P` 个擦除组合的 GF 恢复。
- 跨 chunk、跨条带的变长写入、零填充和逐字节读回。
- 多组参数下单盘故障的 4 worker 并行重建。
- `(8,2,2,16)` 双盘并发故障重建。
- 单 worker 与 4 worker 下重建中途注入第二块盘故障，并验证全卷逐字节还原。
- 非法几何参数拒绝。

当前测试在严格警告、CTest、AddressSanitizer/UBSan 和 ThreadSanitizer 下均通过。
