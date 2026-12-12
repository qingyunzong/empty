# fwimg

`fwimg` 是一个可直接链接到嵌入式升级服务中的 C++20 二进制固件镜像容器
流式解析与边界校验库。它面向不可信上传数据，所有偏移和长度都使用无符号
64 位整数并以减法形式做溢出安全校验。

## 快速接入

```cpp
#include <fwimg/fwimg.hpp>

fwimg::Parser parser;
for (const auto& chunk : incoming_chunks) {
  const auto status = parser.feed(chunk);
  if (status == fwimg::FeedStatus::error) {
    // parser.error().code / offset / field_offset / partition_index
    return reject(parser.error());
  }
}
const fwimg::Result& result = parser.finish();
if (!result.ok()) {
  return reject(result.error);
}
use(result.image);
```

一次处理完整缓冲区：

```cpp
const fwimg::Result result = fwimg::parse(bytes);  // bytes 是 span/vector
```

CMake：

```cmake
add_subdirectory(fwimg)
target_link_libraries(upgrade_service PRIVATE fwimg::fwimg)
```

## 容器格式 v1

所有多字节字段均为小端。所有偏移均相对于容器首字节。头部固定 128 字节。

| 偏移 | 大小 | 字段 |
|---:|---:|---|
| `0x00` | 8 | magic，`FWIMAGE1` |
| `0x08` | 2 | format version，必须为 1 |
| `0x0A` | 2 | header size，必须为 128 |
| `0x0C` | 4 | 全局 flags |
| `0x10` | 8 | `total_size`：整个容器声明的精确字节数 |
| `0x18` | 4 | partition count，上限 4096 |
| `0x1C` | 4 | partition entry size，必须为 56 |
| `0x20` | 8 | partition table offset |
| `0x28` | 8 | partition table size，必须为 `count * 56` |
| `0x30` | 8 | 全局 hash region offset |
| `0x38` | 8 | 全局 hash region size |
| `0x40` | 8 | generation（当前版本号） |
| `0x48` | 8 | minimum version（防回滚下限） |
| `0x50` | 8 | signature region offset |
| `0x58` | 8 | signature region size |
| `0x60` | 4 | 头部 CRC32C，计算时该字段置零 |
| `0x64` | 28 | 保留字段，必须全零 |

分区表项固定 56 字节：

| 相对偏移 | 大小 | 字段 |
|---:|---:|---|
| `0x00` | 4 | partition id，必须唯一 |
| `0x04` | 4 | partition flags |
| `0x08` | 8 | 数据区 offset |
| `0x10` | 8 | 数据区 size |
| `0x18` | 8 | 哈希区 offset |
| `0x20` | 8 | 哈希区 size |
| `0x28` | 4 | partition version |
| `0x2C` | 12 | 保留字段，必须全零 |

全局 flags：`ROLLBACK_ALLOWED=1<<0`、`ROLLBACK_FORBIDDEN=1<<1`、
`SIGNED=1<<2`、`UNSIGNED=1<<3`。分区 flags：
`BOOTABLE=1<<0`、`READ_ONLY=1<<1`、`COMPRESSED=1<<2`、
`ROLLBACK_ALLOWED=1<<3`、`ROLLBACK_FORBIDDEN=1<<4`、
`SIGNED=1<<5`、`UNSIGNED=1<<6`。

`ROLLBACK_ALLOWED` 与 `ROLLBACK_FORBIDDEN` 互斥，`SIGNED` 与
`UNSIGNED` 互斥；出现未知 bit 即拒绝。`generation < minimum_version` 时，
只有显式设置 `ROLLBACK_ALLOWED` 才允许安装，否则报告版本回滚。

## 校验语义

- 头部必须完整、magic/version/header size 正确、CRC32C 正确、保留字段全零。
- 分区表必须完整位于 `total_size` 内，表项大小与数量严格匹配。
- 每个分区数据区、分区哈希区、全局哈希区、签名区必须完整位于容器内。
- 头部、分区表、所有分区数据、所有哈希区、签名区两两不得重叠。
- 分区 id 不得重复；所有重复、越界、重叠都在完成结构解析后统一检查。
- 输入在 `total_size` 之前结束报告截断；在 `total_size` 之后还有任意字节
  报告尾部脏数据，错误偏移恰好等于 `total_size`。
- 解析 payload 时只计数和跳过，不复制、不分配与镜像大小相关的内存。

`Error::offset` 是流中第一个违规字节的绝对偏移；`Error::field_offset`
是声明该违规值的字段绝对偏移；`partition_index` 指出相关表项。
截断错误的 `offset` 是已收到字节数；尾部脏数据错误的 `offset` 是声明结束位置。

## 流式等价性

解析器是显式状态机，状态只由已经接收的字节内容决定，不依赖 `feed()` 的
调用边界。测试对合法与畸形输入都使用 1、2、3、5、7、13、31、64、127、
128、129、1024 字节切分以及随机切分进行对比，`Result`、错误码、错误偏移、
字段偏移、分区索引和解析出的元数据严格一致。

## 资源与性能

- 分区数硬上限 4096，分区表缓冲区上限 229,376 字节。
- 解析 4096 个分区后实测常驻解析器内存约 426 KiB；峰值（含临时范围表）
  仍低于 2 MiB。
- 50 MiB 合法镜像结构解析实测（Release，GCC 15）：

| 输入切分 | 平均延迟 |
|---|---:|
| 整块 50 MiB | < 0.01 ms |
| 64 KiB | < 0.02 ms |
| 4 KiB | < 0.2 ms |
| 512 B | < 1.0 ms |

`payload` 字节不参与密码学摘要计算，因此性能与镜像大小基本无关；本库负责
容器结构、边界和标志校验。上层可在完整校验通过后，对 `hash_region` /
`signature_region` 声明的区域再做所需的密码学验签。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/fwimg_benchmark
```

ASan/UBSan：

```sh
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DFWIMG_ENABLE_SANITIZERS=ON
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-asan --output-on-failure
```

若运行环境使用 ptrace 导致 LeakSanitizer 无法工作，可按上面的
`ASAN_OPTIONS=detect_leaks=0` 关闭 leak 检测；ASan 和 UBSan 本体仍然生效。
