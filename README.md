# 分段完成位图崩溃一致性日志内核（C++20，header-only 可嵌入）

## 要解决的问题

多核写线程通过原子自增获取全局偏移（seq），随后并行把各自的记录拷贝进
预分配的段缓存。若某个慢线程在拷贝中途遭遇突发断电，该段会出现“低偏移
空洞 + 高偏移已写完记录”并存的状态。恢复时若越过空洞继续重放，就会把
本不该生效的高偏移记录当作已提交数据，造成持久化乱序损坏。

本内核用三个协同机制保证持久化视图始终是 `seq = 0..N-1` 的严格连续前缀：

1. **分段完成位图屏障**（`completion_bitmap.hpp`）
   - 每个段一个 64 位原子字，位 `i` 表示段内槽 `i` 已完成拷贝与提交。
   - 写线程在槽内存的普通写之后以 `memory_order_release` 发布位图；
     刷盘线程以 `memory_order_acquire` 观察，release/acquire 同步保证看到
     置位时槽内容必然完整一致。
   - `contiguous_prefix()` 从槽 0 扫描首个未置位位，任何空洞都会让前缀
     在该处停止，高偏移记录无法把前缀“顶”过去。

2. **连续已提交前缀刷盘协调**（`journal.hpp` 的 `flush()`）
   - 刷盘只写入位图观察到的连续前缀内、尚未持久化的槽，按 seq 顺序
     `pwrite`，最后用一次 `fsync` 作为持久化屏障。
   - 屏障成功前不推进已持久化水位；未完成的慢线程槽形成空洞，刷盘绝不
     越过它，因此高偏移记录不可能先于空洞落盘。

3. **崩溃空洞自动截停恢复**（`journal.hpp` 的 `recover()`）
   - 逐槽校验槽头 `magic`、严格递增且连续的 `seq`、载荷长度与 FNV-1a
     校验和；段头同样带 magic/索引/校验和。
   - 遇到第一个无效槽立即截停，绝不越过该槽重放，并 `truncate` 掉截停点
     之后的全部介质内容，杜绝高偏移“孤儿记录”残留。
   - `magic` 非零却校验失败可明确识别为掉电撕裂/位腐烂（`hole_detected`）；
     全零槽表示该槽从未落盘（未提交空洞或干净日志尾部），二者的恢复动作
     完全一致：安全截停、保持连续前缀。

位图本身只驻留在易失段缓存、不参与落盘。持久化恢复只信任介质上的
magic/seq/校验和，这比持久化位图更强：持久化元数据自身在掉电时也可能
被撕裂，而槽级自描述校验能独立判定每条记录是否完整。

## 目录结构

```
include/segment_journal/
  types.hpp               磁盘结构、常量与 FNV-1a 校验和
  block_device.hpp        块设备抽象接口（pwrite/pread/fsync/truncate）
  completion_bitmap.hpp   分段完成位图屏障（release/acquire）
  journal.hpp             预留/提交/前缀刷盘/截停恢复内核
  sim_block_device.hpp    掉电仿真设备（页缓存丢失 + 扇区级撕裂写）
  posix_file_device.hpp   真实文件后端适配，便于直接嵌入
tests/
  test_helpers.hpp        确定性载荷与前缀校验器
  test_deterministic.cpp  7 个确定性单元测试
  test_powerloss.cpp      多写线程 + 刷盘线程 + 随机掉电的并发仿真
```

## 嵌入方式

库是纯 C++20、无第三方依赖的 header-only 库，实现 `IBlockDevice` 后即可
接入裸分区 / NVMe / 文件等任意后端：

```cpp
#include "segment_journal/journal.hpp"

sj::Journal journal = sj::Journal::format(device, sj::JournalOptions{});

// 任意数量写线程并发
auto slot = journal.reserve();                 // 原子自增全局偏移
std::copy(bytes.begin(), bytes.end(),
          slot->payload_buffer.begin());       // 并行拷贝（慢线程可在此断电）
journal.commit(*slot, bytes.size());           // release 发布完成位图

journal.flush();                               // 只刷连续已提交前缀

// 重启后冷恢复，replay 只收到 seq=0..N-1 的连续记录
auto result = sj::Journal::recover(device,
    [](uint64_t seq, std::span<const uint8_t> payload) { /* 重放 */ });
```

## 构建与测试

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure

# 线程消毒（ThreadSanitizer）
cmake -S . -B build-tsan -DSJ_ENABLE_SANITIZERS=ON -DSJ_TSAN=ON
cmake --build build-tsan -j
./build-tsan/test_powerloss 20

# 地址 + 未定义行为消毒
cmake -S . -B build-asan -DSJ_ENABLE_SANITIZERS=ON
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0 ./build-asan/test_powerloss 30

# 提高随机掉电试验次数（默认 60）
./build/test_powerloss 500
```

`test_powerloss` 每个 epoch 随机选择写线程数、记录数、刷盘/掉电间隔与
扇区撕裂概率，约 85% 的 epoch 注入突发掉电；恢复后逐条重算确定性载荷并
验证 seq 连续、字节一致，并断言截停点之后介质全零。验证过的配置下
（含 500 次随机试验、TSan/ASan/UBSan）前缀一致性为 100%。
