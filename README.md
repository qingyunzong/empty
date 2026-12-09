# mdverify — 只读 MD RAID 元数据与跨成员一致性核验库

面向异常掉电恢复场景的可嵌入 C++20 头文件库。它解析并核验：

- Linux MD RAID **v1.x（v1.0/v1.1/v1.2）超级块**，魔数 `0xa92b4efc`；
- 超级块内置的**坏块日志（bad block log）**；
- 内部/外部**写意图位图（write-intent bitmap）**，魔数 `0x6d746962`
  （`"bitm"`），支持 on-disk major version 3（原始位图）与 4（索引+计数器块）。

库本身只读：从不写回成员盘，所有输入均以 `std::span<const uint8_t>` 借用。

## 安全模型

| 威胁（任务要求） | 拦截手段 |
| --- | --- |
| 32 位累加回绕 / 校验和失真 | `Crc32` 全程 `uint32_t` 无符号运算，回绕由语言定义；超级块按内核 `crc32_le(0, ...)` 语义（初值 0、无最终异或）复算 `sb_csum`，并跳过校验字段本身 |
| 越界设备角色下标 | 所有 `dev_roles[]` 槽位先做上限（默认 65535）与镜像边界双重校验；`role >= raid_disks` 且非 faulty/spare/replacement 时上报 `IndexOutOfBounds` |
| 乱序事件计数 | 跨成员比较 64 位 `events`（并校验新 `events_hi` 高位镜像），落后于参考成员即报“out-of-order update” |
| 交叉重叠坏块区间 | 半开区间 `[start, end)` 分类器识别重叠/重复（错误）与相邻（合法），并校验排序、16 位长度与组件容量边界 |
| 恶意长度字段导致 OOB | 所有磁盘访问经 `ByteReader` 边界检查；`max_dev`、`bblog_numentries`、`sync_size`、v4 指针均有硬上限与转义检查，绝不依据不可信下标做裸指针运算 |
| v4 位图指针环/别名 | 索引指针保留/非数据块判定 + 已访问块去重，环或别名上报 `OverlapConflict` |

硬结构错误（截断、魔数错误、版本不支持）通过 `Result<T>::Error` 返回；
有界但畸形的字段通过 `Issue`（info/warning/error）挂在解析结果上，
保证单个坏成员不会中断其余成员的核验。

## 并发与性能

- 解析函数为纯函数：无可变全局状态（CRC 表为 `constexpr` 常量），
  对同一只读输入并发调用、或对独立输出并发调用均无数据竞争。
  `build-tsan` 在 ThreadSanitizer 下验证通过。
- 位图扫描按 64 位字 + `std::popcount` 执行。基准（Release，单核）：
  - 1 万 chunk v3 位图：约 **0.01 ms**（预算 20 ms，余量 >1000 倍）；
  - 1 万 chunk v4 位图：约 **0.04 ms**；
  - 100 万 chunk v3 密集位图：约 6 ms；40 万 chunk v4：约 2 ms。
- 零崩溃：`tests/test_fuzz.cpp` 以数千条随机/变异字节流轰击全部解析器，
  ASan+UBSan 构建下无任何越界或未定义行为（LSan 需在受限沙箱中关闭：
  `ASAN_OPTIONS=detect_leaks=0`）。

## 目录结构

```
include/mdverify/
  types.hpp        错误码/Issue/Result、魔数与布局常量
  endian.hpp       边界安全的小端读取器
  crc32.hpp         反射 CRC32（内核变体 + 标准 zlib 变体）
  superblock.hpp   mdp_superblock_1 解析与 sb_csum 复算
  badblocks.hpp    坏块日志解析与区间冲突分类
  bitmap.hpp       v3/v4 写意图位图解析与 popcount 扫描
  array_verify.hpp 跨成员一致性核验入口 verify_array()
  mdverify.hpp     总括头
tests/             47 项单元/模糊/并发测试
bench/             位图扫描性能基准（含 20 ms 预算断言）
examples/          inspect CLI（sb | bitmap 两种模式）
```

## 集成

CMake（接口目标自动携带 C++20 要求与头路径）：

```cmake
add_subdirectory(path/to/mdverify)
target_link_libraries(your_firmware PRIVATE mdverify)          # 普通目标
target_link_libraries(your_firmware PRIVATE mdverify_hardened) # 额外 -fno-exceptions -fno-rtti
```

最小用例：

```cpp
#include "mdverify/mdverify.hpp"

mdv::MemberView members[2];
members[0].name = "sda";
members[0].superblock_image = sda_bytes;
members[1].name = "sdb";
members[1].superblock_image = sdb_bytes;

mdv::ArrayReport report = mdv::verify_array(members);
for (const mdv::Issue& issue : report.issues) {
    // severity / code / message，决定是否允许重建
}
const bool safe_to_rebuild = report.ok();
```

单独解析：

```cpp
auto sb = mdv::parse_superblock_1(image);          // Result<Superblock1>
auto bm = mdv::parse_bitmap(bitmap_image);         // Result<BitmapInfo>
if (sb) {
    auto log = mdv::parse_bad_block_log(image, sb.value());
}
```

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
(cd build && ctest --output-on-failure)
./build/bench/mdverify_bench

cmake -S . -B build-asan -DMDVERIFY_ASAN=ON \
      -DMDVERIFY_BUILD_BENCH=OFF -DMDVERIFY_BUILD_EXAMPLES=OFF
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0 ./build-asan/tests/mdverify_tests

cmake -S . -B build-tsan -DMDVERIFY_TSAN=ON \
      -DMDVERIFY_BUILD_BENCH=OFF -DMDVERIFY_BUILD_EXAMPLES=OFF
cmake --build build-tsan -j && ./build-tsan/tests/mdverify_tests
```

## 范围说明

- 位图 major version 0/1（legacy cluster）与多级 v4 索引树显式拒绝/告警，
  不做猜测式解析，避免误重建。
- 库不解释 RAID 布局算法本身，只负责元数据可信度与盘间状态对齐；
  重建决策交给上层恢复策略。
