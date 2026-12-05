# dm-integrity 风格块层数据完整性保护库（C++17，零第三方依赖）

面向虚拟化块设备驱动层的可嵌入库，实现 Linux `dm-integrity` 架构的两个核心机制：

1. **交错（Interleave）元数据/数据布局映射**：元数据标签区与数据区按 Interleave 段交替排列，
   精确计算任意逻辑扇区的物理数据扇区地址与物理标签字节偏移；标签按字节连续打包，
   正确处理 `4 / 16 / 32` 字节以及 `12 / 20 / 24` 等任意长度标签跨元数据扇区边界的情况。
2. **带 `commit_id` 与双校验和的环形日志（WAL）**：每次写入先把“新数据 + 新标签”编码为
   一个日志区段（Segment），段头含递增 64 位 `commit_id`、头部 CRC32C 与载荷 CRC32C；
   固定槽位环形回绕；恢复时严格校验所有槽位，按模 2^64 后继关系构建连续提交链，
   只回放选中的、连续完整且合法递增的已提交区段；撕裂/半提交/校验失败区段被截断并上报；
   旧世代残留链不会被回放。
3. **读路径实时校验与精确故障定位**：读时重算标签并与元数据区标签比对，静默位翻转
   （Bit Rot）时返回受影响的逻辑扇区号、期望（介质存储）标签、实测（重算）标签及
   逐字节差异位置；支持 CRC32C（4 字节）与 HMAC-SHA256 截断（1..32 字节，内置 SHA-256）。

库本身只依赖 C++17 标准库；测试使用自带的极简断言框架，不依赖 Catch2/GoogleTest。

## 目录结构

```
include/dm_integrity/
  endian.hpp            小端编解码
  checksum.hpp          编译期 CRC32C（Castagnoli）表与计算
  sha256.hpp            SHA-256 与 HMAC-SHA256（RFC 2104/4231）
  tags.hpp              ITagCalculator：Crc32cTagCalculator / HmacSha256TagCalculator
  block_device.hpp      IBlockDevice 接口、字节粒度跨扇区读写、MemoryBlockDevice
  layout.hpp            LayoutConfig / LayoutGeometry 映射公式 / 超级块格式
  journal.hpp           日志段格式、JournalRing、链式恢复与 RecoveryReport
  integrity_device.hpp  IntegrityDevice：format/open/write/read/verify_all 与故障事件
src/                    上述接口的实现（静态库目标 dm_integrity）
tests/                  2900+ 检查的 CTest 套件（4 个测试文件）
examples/basic_usage.cpp  端到端演示（写入→校验→注入位翻转→报告 LBA/标签差异）
```

## 构建与测试

要求 CMake ≥ 3.16 与支持 C++17 的编译器（已在 g++ 15 下验证）。严格警告选项
`-Wall -Wextra -Wconversion -Werror` 已通过 `add_compile_options` 对库、测试、示例统一生效。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

# 直接运行测试二进制（输出每个用例与统计）
./build/tests/dm_integrity_tests

# 演示程序
./build/examples/dm_integrity_basic

# 可选：AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-san -DDM_INTEGRITY_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-san -j && ASAN_OPTIONS=detect_leaks=0 ./build-san/tests/dm_integrity_tests
```

可选 CMake 选项：`DM_INTEGRITY_BUILD_TESTS`（默认 ON）、
`DM_INTEGRITY_BUILD_EXAMPLES`（默认 ON）、`DM_INTEGRITY_SANITIZE`（默认 OFF）。

## 物理布局与映射公式

设扇区大小为 `S`（默认 512），每个 Interleave 段含 `I` 个逻辑数据扇区，标签长度 `T`。

```
物理扇区:
  [0, SB)                              超级块（1 扇区，128 字节镜像 + CRC32C）
  [SB, SB + J)                         环形日志：slots 个固定槽，每槽 slot_sectors 扇区
  [B, device_end)                      Interleave 段 k = 0,1,...:
      元数据块: [Mk, Mk + M)           标签打包区，M = ceil(I*T / S) 扇区
      数据块  : [Mk + M, Mk + M + I)  I 个逻辑数据扇区
  B  = SB + J ;  Mk = B + k*(M + I)
```

对逻辑扇区 `L`：

```
section = L / I ; within = L % I
物理数据扇区 = Mk + M + within
标签绝对字节偏移 = Mk * S + within * T
```

标签按 `within * T` 连续字节打包，因此当 `T` 不整除 `S`（例如 `T=12/20/24` 与 `S=512`）
时，单个标签可能跨越两个元数据扇区；`read_byte_range/write_byte_range` 与
`LayoutGeometry::tag_sector_location()` 负责跨扇区 gather 与读-改-写，相邻标签不受影响。

日志槽大小按最大批次自动计算：
`slot_bytes >= 64 + max_batch * (32 + T + S)`，并向上取整到扇区。

## 日志段格式与恢复语义

每个槽（Slot）最多存放一个段，段从槽首开始，整槽写入（尾部清零）：

```
SegmentHeader (64 字节, 小端):
  0   u32 magic = 'D','M','J','S' (0x534A4D44)
  4   u16 version = 1
  6   u16 header_size = 64
  8   u32 flags (bit0 = CHECKPOINTED)
  12  u32 header_crc32c  (对 [0,64) 计算，本字段置零)
  16  u64 commit_id
  24  u32 segment_length
  28  u32 entry_count
  32  u32 payload_crc32c (对 [64, segment_length))
  36  28 字节保留零

Entry (32 字节头 + tag[T] + data[S]):
  0  u64 logical_sector ; 8 u32 tag_size ; 12 u32 data_bytes ; 16 u32 entry_length
```

写入协议（`IntegrityDevice::write_sectors`）：

1. 为每个扇区计算标签，构造含数据与标签的 entries；
2. `JournalRing::commit` 分配单调递增 `commit_id`（`u64` 自然回绕），
   槽位 `slot = commit_id % journal_slots`，编码并整槽落盘（提交点）；
3. 把段内数据写入数据区、标签写入交错元数据区并 flush（Checkpoint）；
4. 将槽头 `flags |= CHECKPOINTED` 并重算头部 CRC。

崩溃恢复（`IntegrityDevice::open` → `JournalRing::recover`）：

- 逐槽校验 magic/version/头部 CRC/载荷 CRC/结构边界；失败槽分类为
  `BadHeaderCrc / BadPayloadCrc / LengthOutOfRange / StructuralError / BadMagic`，
  作为撕裂或残留段截断并上报，绝不回放；全零空槽为正常空闲。
- 对有效段按模 2^64 后继关系 `id -> id+1`（`UINT64_MAX -> 0` 标记跨翻转链）构建极大连续链。
- 用 RFC1982 半空间规则选择“链头最新”的活动链；旧世代残留链（含合法校验但不连续的
  旧 `commit_id`）进入 `RecoveryReport.chains` 但不被选中。
- 设备模式只回放活动链中未置 `CHECKPOINTED` 的段（按 root→head 顺序，逐 entry 应用
  数据/标签），成功后补置检查点标志；已检查点段跳过。回放幂等，重复 open 不会重复应用。

## 读路径与位翻转报告

`read_sectors(lba, count, out)` 对每个逻辑扇区：读物理数据扇区 → 用配置的标签算法重算 →
经跨扇区字节读取出存储标签 → 比较。不一致时生成 `CorruptionEvent`：

- `logical_sector`：受影响逻辑扇区号（精确到扇区）；
- `stored_tag`：元数据区中的期望/参考标签（若标签区本身翻转，它就是被污染的存储值）；
- `computed_tag`：从读到的数据重算出的标签；
- `differing_tag_bytes` / `diff_hex()`：逐字节差异位置与 `idx:expected->actual` 表示。

`verify_all(events)` 分块扫描整个逻辑空间，返回按 LBA 升序的全部事件。

## 嵌入到虚拟化块设备驱动

实现 `dm_integrity::IBlockDevice` 即可接入真实后端（virtio-blk / 内存盘 / 文件镜像等）：

```cpp
class MyVirtioBlock : public dm_integrity::IBlockDevice {
public:
    uint64_t sector_count() const override;
    uint32_t sector_size() const override { return 512; }
    bool read_sector(uint64_t sector, uint8_t* buf) const override;
    bool write_sector(uint64_t sector, const uint8_t* buf) override;
    bool flush() override;  // 映射到 virtio flush / 缓存屏障
};
```

然后用 `dm_integrity::IntegrityDevice::format/open` 管理映射与日志，驱动读写路径改为调用
`write_sectors/read_sectors`；检测到 `ReadStatus::Corruption` 时可按事件中的 LBA 上报
virtio 错误或触发上层重试/修复策略。库通过 `bool / Report / error 字符串` 返回运行时错误
（仅标签截断长度非法等构造参数错误会抛 `std::invalid_argument`）。

## 测试覆盖与需求对应

| 需求场景 | 测试位置 |
| --- | --- |
| 交错偏移映射（锚点公式、4/16/32、跨边界打包、非 2 次幂 Interleave、超级块） | `tests/test_layout.cpp` |
| 撕裂日志截断恢复（载荷/头 CRC 失败、半段部分写、好段仍回放、二次恢复幂等） | `tests/test_journal.cpp`、`tests/test_integrity.cpp`（`test_torn_journal_recovery_end_to_end`） |
| 环形回绕覆盖（12 次提交超 4 槽、槽位轮换、UINT64_MAX→0 链识别、全栈 64 位翻转） | `tests/test_journal.cpp`、`tests/test_integrity.cpp` |
| 旧区段残留脏数据严格甄别（旧连续链/缺口链不回放、重复 commit 诊断） | `tests/test_journal.cpp` |
| 静默位翻转检出（数据位翻转、标签位翻转、多扇区排序、HMAC 16/32） | `tests/test_integrity.cpp` |
| CRC32C / SHA-256 / HMAC-SHA256 标准向量 | `tests/test_crypto.cpp` |

测试套件共约 2900 个断言检查，正常构建下 `ctest` 全部通过；ASan+UBSan 构建同样零报告。
