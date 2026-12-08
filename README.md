# lsfs — 嵌入式 NOR Flash 日志文件系统内核（C++17 标准库）

参考 LittleFS 的双块元数据对（metadata pair）与 CTZ 倒序跳表设计，面向嵌入式
闪存驱动层的日志文件系统内核。**内核与测试只依赖 C++17 标准库**；块设备为
进程内内存模拟（NOR 语义：擦除为 `0xFF`、编程只能把位从 1 清 0，按位 AND），
并内置可在任意字节位置注入掉电截断的故障设备。

## 构建与测试

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure

# 单测可直接运行（支持用例名过滤）
./build/tests/test_unit
./build/tests/test_meta_fault
./build/tests/test_fs_functional
./build/tests/test_crash_matrix

# 端到端演示（建目录/大文件/随机读/注入掉电/重挂载校验/fsck）
./build/lsfs_demo

# 可选：ASan + UBSan（沙箱内 LeakSanitizer 受 ptrace 限制时加
# ASAN_OPTIONS=detect_leaks=0）
cmake -S . -B build-san -DLSFS_ENABLE_SANITIZERS=ON
cmake --build build-san -j && ctest --test-dir build-san
```

CTest 共 5 个目标：`demo_smoke`、`test_unit`、`test_meta_fault`、
`test_fs_functional`、`test_crash_matrix`，全部通过；合计约 8 万条断言。

## 目录结构

```
include/lsfs/
  crc32c.hpp        CRC-32C（Castagnoli，校验值 "123456789"=0xE3069283）
  block_device.hpp  BlockDevice 接口、MemoryBlockDevice、FaultBlockDevice、LE 编解码
  block_allocator.hpp 位图分配器（挂载时按可达块重建）
  ctz.hpp            CTZ 公式、容量闭式、跳表定位与字节寻址
  metadata.hpp      标签字编解码、块扫描、MetaSegment（双块对）、MetaChain（链式对）
  dir_codec.hpp      目录项 EntryRecord 序列化与日志折叠
  filesystem.hpp     Filesystem 路径 API、COW 文件版本、可达性遍历、fsck
src/                上述头文件的实现
tests/              自研轻量测试框架 + 4 个测试可执行文件
demo/demo.cpp       端到端演示
```

## 磁盘格式

### 元数据块（目录 = 双块元数据对，可链式扩展）

每个物理块布局：

```
偏移 0 : uint32 LE  rev   32 位单调递增修订号（整块重写时 +1，模 2^32 回绕）
偏移 4 : 变长标签记录流
```

标签字为 32 位（LittleFS 风格位域）：

| 位 | 字段 | 说明 |
|---|---|---|
| 31 | valid | 标签有效位 |
| 28..30 | type | 1=UPSERT 目录项，2=DELETE，3=CHAIN 链指针，7=CRC 收尾 |
| 20..27 | id | 条目标识（inode 低 8 位） |
| 0..19 | length | 载荷字节数 |

每条记录 = `uint32 encodedTag` + `length` 字节载荷。编码采用前序 32 位标签异或
链：`encoded = rawTag XOR prevRaw`；流中第一条标签的 `prevRaw` 取块首 `rev`，
其后取上一条**原始**标签字（CRC 标签也参与链式延续）。

每次提交是一个批次：若干数据标签 + 一个 `TAG_CRC` 收尾标签，其 4 字节载荷为
**本批数据标签的全部已编码记录字节**的 CRC-32C。一次提交的镜像由单次
`program()` 写入，故障注入可精确切在任意字节。

### 挂载恢复

1. 分别扫描元数据对的两块：从偏移 4  Walking XOR 链，逐条解码；遇到 CRC 标签
   时重算 CRC，匹配则该批次闭合有效，否则判定为未闭合的半截提交并停止扫描
   （其后的撕裂字节一律丢弃）。
2. 在两块中选取**含有 CRC 有效批次**且 `rev` 最新的块作为权威：新旧按
   `(int32)(a - b) > 0` 的模 2^32 无符号差值判定，正确处理 0xFFFFFFFF→0 回绕。
3. 按链顺序重放权威块的全部有效批次得到目录状态；若有效尾之后存在非 `0xFF`
   撕裂字节，标记 `tornTail`，下一次提交前先压缩，避免在未擦除区域追加。

### 压缩与链式分裂

- 写入偏移超过水位（默认块大小的 3/4，测试可配 1/2）、批次放不下、或存在
  撕裂尾时，触发 `MetaChain::consolidate()`。
- **整链压缩**：沿链收集全部标签并按序折叠（UPSERT 以 inode 为准取最新，
  DELETE 生效），得到当前全部存活目录项——被覆盖/删除的历史标签彻底剔除。
- 若折叠镜像仍超过半块容量（`blockSize/2`），用贪心装箱把存活标签分成若干组，
  每组镜像 ≤ 半块；第 0 组复用链头元数据对，其余每组分配一个新的双块对，
  组间用 `TAG_CHAIN`（下一对的两个物理块号）串联。
- 崩溃安全顺序：先写完所有新链段（尚不可达）→ 最后用一次带 CRC 的块镜像
  重写链头对（`rev+1`，写向另一块）作为决定性切换 → 切换成功后回收旧链段的
  物理块。任意字节处掉电时，要么旧链完整权威，要么新链完整可见，不会出现
  混合状态；新分配但未挂链的孤儿块在下次挂载时由可达性重建分配器自动回收。

根目录固定使用物理块 0/1；子目录的头对块号保存在父目录的 UPSERT 载荷中。

### 文件数据块：CTZ 倒序跳表 + COW

常规文件的每个逻辑块序号 `n`（从 0 开始）对应一个物理数据块：

- `n == 0`：无指针头，整块为数据区；
- `n > 0`：块首存放 `ctz(n)+1` 个 `uint32` 前驱指针，按 `j=0..ctz(n)` 依次指向
  序号 `n-1, n-2, n-4, ..., n-2^j`（即 `n-1、n-2、n-4 直至 n-2^ctz(n)`），
  指针数组之后紧跟该块数据。

各序号块数据容量为 `c(n)=BS-4*(ctz(n)+1)`（n=0 时为 BS），逻辑偏移到序号的
累计容量有闭式 `B(k)=Σ_{i<k}c(i)=k·BS-4·(2(k-1)-popcount(k-1))`，据此二分
定位序号，再沿 CTZ 指针 `O(log N)` 跳到物理块。单测用 128 块合成链验证全部
偏移字节寻址正确，最坏跳数 12（≤ 2·log₂N+4）；140 KB 大文件（约 278 块）
实测随机定位最多 11 跳。

写采用写时复制新版本链：命中区间之前的前缀序号共享旧物理块（绝不改写历史
块），受影响后缀分配新块、复制/修补数据并重建 CTZ 指针；新文件状态
（size/head/headOrdinal）通过目录日志的一次 CRC 提交发布，提交成功后才释放
旧后缀块。截断按同样机制收缩链；删除文件释放整条当前 CTZ 链。

### 分配与无泄漏核验

`BlockAllocator` 为位图分配器。挂载时 `walkReachable()` 从根对出发，折叠各
目录链后遍历所有存活子目录对与文件 CTZ 链，得到可达块集合并重建位图；
`checkConsistency()` 比对分配位图与可达集合（missing/extra），测试在每个
关键操作后调用。删除/截断/COW 切换后旧块立即归还；掉电留下的孤儿块在重挂载
时自动回收。

## 故障注入测试（核心验收）

`FaultBlockDevice` 包装任意 `BlockDevice`，提供：

- `armCutAtBytes(k)`：相位窗口内按累计编程字节预算截断，跨越预算的 `program`
  只写前缀并抛出 `PowerLoss`（模拟掉电）；先以计数模式测量该相位完整字节数
  `L`，再对 `k=0..L` 逐字节建全新设备复现。
- `armSingleCallPrefix(k)`：下一次 `program` 调用截断到前 k 字节。

测试分三层：

1. `test_unit`：CRC 标准向量、标签位域、CTZ 公式/容量闭式/偏移性质/合成链
   字节寻址与跳数界、rev 回绕比较（57,890 条断言）。
2. `test_meta_fault`：直接驱动元数据引擎，对**提交批次**（25 个位置）、
   **压缩镜像**（21 个位置）、**分裂全流**（141 个位置，含新对写入、决定性
   链头切换、尾部追加三段边界）逐字节掉电，核验恢复标签序列与链段数。
3. `test_crash_matrix`：混合工作负载（多级目录、12+ 条目逼出压缩/分裂、
   300 字节文件多数据块、删除、截断），对 22 个操作的整条编程流枚举
   **5,651 个截断位置**；每次掉电后重挂载，用独立参考模型（内存目录树 +
   `std::vector<uint8_t>` 参考字节数组）递归比对，接受“操作前”或“操作后”
   两个原子边界状态（截断尾缺失字节恰为 `0xFF` 时提交仍可合法闭合，属合法
   的后状态），任何混合/残缺状态即失败；另含“撕裂尾恢复后继续写入”用例
   （17,090 条断言）。

`test_fs_functional` 还包含：140,000 字节大文件分块写入后重挂载全量比对、
300 次随机读与 200 次随机写（定期重挂载）对照 PRNG 参考数组、五级截断+
再扩展、30 轮建/写/删循环的块无泄漏、60 条目单目录逼出 61 个链段后全量
内容校验、以及“删除早期链段中的条目后继续压缩/分裂，重挂载删除仍生效”的
回归用例。

## 公共 API 速览

```cpp
lsfs::MemoryBlockDevice dev(/*blockSize=*/256, /*blockCount=*/512);
lsfs::Filesystem fs(dev);
fs.format();                 // 初始化根目录对（块 0/1）
fs.mkdir("/logs");
fs.createFile("/logs/a.bin");
fs.writeAt("/logs/a.bin", 0, data.data(), data.size()); // COW 随机写
std::vector<uint8_t> buf(n); std::size_t got;
fs.readAt("/logs/a.bin", off, buf.data(), n, got);      // CTZ O(log N) 定位
fs.truncate("/logs/a.bin", 1024);
fs.unlink("/logs/a.bin");
fs.listDir("/logs", entries);
fs.checkConsistency(&report);  // 分配位图 vs 可达块

// 掉电测试：
lsfs::FaultBlockDevice fault(dev);
fault.armCutAtBytes(k);
try { fs.writeAt(...); } catch (const lsfs::PowerLoss&) {}
lsfs::Filesystem recovered(dev); recovered.mount();
```

## 设计与需求对照

- 整块擦除 `0xFF` 后写入、NOR 仅 1→0：`MemoryBlockDevice` 与故障设备统一模拟。
- 双块元数据对 + 块首 32 位单调 rev + XOR 链变长标签（valid/type/id/length）
  + CRC-32C 收尾：`metadata.hpp/cpp`。
- 按模 2³² 差值比较 CRC 有效最高 rev、丢弃未闭合半截提交：`scanMetadataBlock`
  与 `MetaSegment::load`。
- 超阈值原地压缩、剔除覆盖/删除标签、rev+1 写另一块：`MetaSegment::compactWrite`
  与 `MetaChain::consolidate`。
- 压缩后仍超半块则分裂为链式双元数据对：`partitionGroups` + `TAG_CHAIN`。
- CTZ 倒序跳表（`ctz(n)+1` 个指针，n-1/n-2/n-4…）、O(log N) 定位、COW 追加
  不改写历史块：`ctz.hpp` 与 `Filesystem::rebuildFileChain`。
- 提交/压缩/分裂任意字节掉电注入与挂载完整性核验：`tests/test_meta_fault.cpp`、
  `tests/test_crash_matrix.cpp`。
- 参考字节数组大文件随机读写、截断、物理块无泄漏：`tests/test_fs_functional.cpp`。
