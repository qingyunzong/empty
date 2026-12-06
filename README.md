# machochain — C++17 Mach-O Chained Fixups & Export Trie 库

零第三方依赖、可嵌入的 C++17 库，实现现代 Mach-O（macOS/iOS）
`LC_DYLD_CHAINED_FIXUPS`（`DYLD_CHAINED_PTR_64` / `DYLD_CHAINED_PTR_64_OFFSET`）
链式修正的位域编解码、按页链头结构（`dyld_chained_starts_in_image` /
`dyld_chained_starts_in_segment`）序列化与安全遍历，以及
`LC_DYLD_EXPORTS_TRIE` 前缀压缩基数树（Export Trie）的构建、序列化、
查询与严格反序列化校验，并提供端到端内存镜像装载器（slide + 导入符号
解析回调，原地修补 Rebase/Bind 并回读校验）。

编译选项严格使用 `-Wall -Wextra -Wconversion -Werror`（库与测试均开启）。

## 目录结构

```
include/machochain/
  error.hpp          # Error 异常类型（所有恶意/非法输入均抛出）
  span.hpp           # C++17 ByteSpan（std::span 的最小替代）
  byteio.hpp         # 越界检查的小端 ByteReader/ByteWriter 与严格 ULEB128
  chain_format.hpp   # 64 位链式指针位域打包/解包（纯 inline 头文件）
  image.hpp          # MemoryImage / SegmentImage 可变内存镜像模型
  chain_starts.hpp   # 链头/导入表模型、fixups blob 编解码、链接侧写词
  export_trie.hpp    # ExportTrieBuilder / ExportTrie 查询器
  loader.hpp         # loadChainedFixups() / validateChainedLayout()
src/
  chain_starts.cpp   # 链布局、blob 序列化/严格解析、槽位编码
  export_trie.cpp    # 压缩 Trie 构建、偏移布局、严格解析/查询/枚举
  loader.cpp         # 安全链遍历、原地修补与一致性校验
tests/               # 24 个用例的微型注册式测试框架 + 三个测试套件
examples/demo.cpp    # 仅使用公开 API 的端到端示例（mc_demo）
CMakeLists.txt       # machochain 静态库 + mc_tests + mc_demo + CTest
```

## 构建与测试

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure

# 单独运行某个套件（过滤器匹配测试名前缀）
./build/mc_tests chain    # 位域 / blob 编解码 / 结构拒绝（9 项）
./build/mc_tests trie     # Trie 构建/查询/恶意输入（7 项）
./build/mc_tests loader   # 端到端装载 / 恶意链拒绝（8 项）

# 端到端示例
cmake --build build --target mc_demo
./build/mc_demo
```

ASan+UBSan 验证（在 `$TMPDIR` 下建独立构建目录）：

```bash
cmake -S . -B "$TMPDIR/mc-san" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
cmake --build "$TMPDIR/mc-san" -j
ASAN_OPTIONS=detect_leaks=0 "$TMPDIR/mc-san/mc_tests"
```

## 链式指针位域（与 mach-o/fixup-chains.h 一致）

64 位小端槽位字的精确位位置（显式移位实现，不依赖 C 位域/端序）：

| 位段 | 宽度 | 含义 |
| --- | --- | --- |
| bit 63 | 1 | `bind` 判别位（0=Rebase，1=Bind） |
| bits 51..62 | 12 | `next`：到页内下一修正点的跨距，单位 **4 字节** |
| bits 0..35 | 36 | Rebase `target` 低 36 位 |
| bits 36..43 | 8 | Rebase `high8` 字段 |
| bits 44..50 | 7 | Rebase 保留位（编码恒 0） |
| bits 0..23 | 24 | Bind `ordinal`（导入表序号） |
| bits 24..31 | 8 | Bind `addend`（指针内 8 位加数） |
| bits 32..50 | 19 | Bind 保留位（编码恒 0） |

格式 ID 使用上游真实取值：`DYLD_CHAINED_PTR_64 = 2`、
`DYLD_CHAINED_PTR_64_OFFSET = 6`（另定义了 `ARM64E=1`、`PTR_32=3` 等常量）。

地址域语义：

- `DYLD_CHAINED_PTR_64`：`target` 是链接期 VM 地址。按 Apple ld64/lld 写入
  方式，`high8` 字段保存目标 VA 的最高字节（VA bits 56..63），还原为
  `vmAddr = target36 | high8 << 56`（bits 36..55 必须为 0，编码器强制校验）；
  装载后 `patched = vmAddr + slide`。
- `DYLD_CHAINED_PTR_64_OFFSET`：`target` 是相对镜像基址的 44 位偏移，
  组合为 `offset = target36 | high8 << 36`；装载后
  `patched = imageLinkBase + slide + offset`（`LoadOptions.imageLinkBase`）。

页链头结构按线上布局序列化（小端、无填充歧义，读取全部走边界检查）：

- `dyld_chained_starts_in_image`：`u32 size`、`u32 seg_count`、
  `u32 seg_info_offset[seg_count]`（偏移相对该结构起点；`0` 表示该段无链）。
- `dyld_chained_starts_in_segment`：`u32 size`、`u16 page_size`、
  `u16 pointer_format`、`u64 segment_offset`、`u32 max_valid_pointer`、
  `u16 page_count`、`u16 page_start[page_count]`。固定头 22 字节。
- `page_start`：`0xFFFF`（`DYLD_CHAINED_PTR_START_NONE`）表示空页；
  `<0x8000` 为页内首修正点字节偏移；`0x8000`（`START_MULTI`）表示
  尾随 `chain_starts[]` 多链溢出表（解析器完整校验该表，装载器按
  “低 15 位为表索引、末项带 `START_LAST` 位”遍历）。

链接侧 `encodeChainedSites()` 按 `(page, offset)` 升序排列站点，自动计算
每个 `next = (下一槽偏移 - 当前槽偏移) / 4`，校验 8 字节对齐、页内/段内
边界与 12 位范围，并把打包字写入镜像槽位；`writeChainFixupsBlob()` 产出
完整 payload（fixups 头 + starts + 导入表 `DYLD_CHAINED_IMPORT`/
`_ADDEND`/`_ADDEND64` + NUL 结尾符号池）。

## Export Trie

节点线格式（与 `LC_DYLD_EXPORTS_TRIE` 相同）：

```
node := uleb128 terminalSize
        [terminalSize 字节终端信息]
        uleb128 childCount
        child* := NUL 结尾 edge 前缀串 + uleb128 子节点偏移（相对 trie 起点）
```

终端信息：`uleb128 flags` 后按标志位选择载荷：

- 普通/弱定义/TLV/绝对符号：`uleb128 address`（flags 含
  `WEAK_DEFINITION=0x04`、kind 0..2）；
- Re-Export：`uleb128 libOrdinal` + NUL 结尾的被转发符号名（支持别名，
  导出路径名与转发名可不同，`REEXPORT=0x08`）；
- Stub+Resolver 延迟解析：`uleb128 stubOffset` + `uleb128 resolverOffset`
  （`STUB_AND_RESOLVER=0x10`）。

`ExportTrieBuilder` 做前缀压缩（插入时公共前缀合并、边标签在部分重叠处
分裂），子边按字典序确定性输出；序列化用不动点布局精确计算 ULEB 偏移。
`ExportTrie::parse()` 是严格的安全解析器：

- ULEB128 截断、超过 10 字节、第 10 字节越出 64 位均抛 `Error`；
- 终端长度、子节点偏移、edge C 串、导入名全部做缓冲区边界检查；
- 用已访问偏移集合拒绝环状节点与共享/DAG 节点，并有递归深度上限；
- 校验未知 flags 位、非法 kind、childCount 与剩余字节的一致性。

查询 `lookup(name)` 走最长前缀匹配；`enumerate()` 以 DFS（字典序）返回
全部导出，`verify()` 复核结构。

## Loader

```cpp
MemoryImage image;                 // 按 load-command 顺序的段字节
ChainBlob blob = parseChainFixupsBlob(bytes);
auto resolver = [&](const ImportRecord& imp, uint32_t ordinal,
                    uint8_t addend) -> uint64_t {
    return mySymbolTable.lookup(imp.name); // 外部导入运行时地址
};
LoadReport report = loadChainedFixups(image, blob, /*slide=*/0x1234000,
                                      resolver);
// report.rebaseCount / report.bindCount / report.fixups
```

装载分两阶段：先完整遍历所有段/页链做结构与边界校验并计算每个修补值
（任何恶意链在变更前抛错），再原地写 64 位指针并回读比对。安全检查包括：
段索引匹配、格式仅支持两种 64 位编码、`START_NONE` 空页跳过、槽位 8 字节
对齐、槽位与 `next` 跳转不得越出页边界/段镜像、链内偏移重复（环）检测、
bind ordinal 不得超出导入表、解析回调异常直接传播。

## 测试覆盖（CTest）

- `mc_chain_codec`：两种位域的精确位位置/保留位/判别位、范围校验、
  `high8` 乱序还原往返、严格 ULEB128 溢出、blob 格式 1/2/3 往返与
  空页 `START_NONE`、截断/越界容器拒绝、错位/重复槽/超大跨距拒绝。
- `mc_export_trie`：公共前缀与边分裂（正/逆序插入）、Re-Export 库序号与
  别名、弱定义/TLV/绝对/Stub+Resolver 终端、4000 符号大规模树构建-查找-
  枚举全量比对、环状偏移/越界子偏移/ULEB 溢出/荒谬 childCount 拒绝、
  空 trie 与单符号。
- `mc_loader`：跨 4 页含 1 个 `START_NONE` 空页的 4 Rebase + 3 Bind
  混合链构造→序列化→解析→slide 修补，逐槽比对期望值与计数；
  slide=0、`PTR_64_OFFSET` 两种基址语义；`next=0xFFF` 越页、ordinal 越界、
  解析器异常、空回调、段数不匹配均安全拒绝且无部分修补。

## 嵌入方式

直接把 `include/machochain/` 与 `src/*.cpp` 加入目标，或在 CMake 中
`add_subdirectory` 本仓库后链接 `machochain`（PUBLIC 导出 `include/`）。
仅需 C++17 标准库，无第三方依赖。
