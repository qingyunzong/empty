# meta_csum — 日志文件系统元数据带种子校验与防错位写核心库

零外部依赖的可嵌入 C++17 静态库，实现 ext4 `metadata_csum` 风格的分层种子
CRC32C 校验体系。块内容完好但被写到错误物理位置（错位写 / Misdirected
Write）、旧代次残留块被复写（丢失写 / Lost Write）、以及跨卷混入块，都会在
读取校验瞬间暴露。

## 构建与测试

```sh
cmake -S . -B build && cmake --build build && ctest --test-dir build
# 或直接：
make
```

库与测试均以 `-Wall -Wextra -Wconversion -Werror` 编译（另验证过
`-Wpedantic -Wshadow -Wsign-conversion` 下也零警告）。

## 分层种子模型

1. 卷种子：`seed = crc32c(0xFFFFFFFF, fs_uuid)`，保留未取反的原始 CRC 状态
   以便继续链式更新；种子独立持久化在超级块的 `metadata_csum_seed` 字段。
2. 每类元数据在种子上再串联固定小端编码的逻辑身份，然后对整个块计算
   CRC32C；计算时校验和槽位严格按全零喂入（块自身从不校验自己）。

| 块类型 | 串联身份 | 校验和存放 |
| --- | --- | --- |
| Inode | `(ino, i_generation)` | 0x7C 低 16 位 + 0x7E 高 16 位 |
| Extent 树节点 | `(ino, i_generation, logical_block)` | 块头 0x0C 的 32 位 |
| 目录块 | `(dir_ino, dir_gen)`，尾块 `rec_len=12, file_type=0xDE` | 尾部 12 字节内偏移 0x08 |
| 位图块 | `(block_no)` | 块末 4 字节 |

所有多字节磁盘字段固定小端，宿主机字节序无关。

## 关键机制

- **Inode 16+16 拆分校验和**：`inode_read_checksum` /
  `inode_write_checksum` 拼装 32 位 CRC；两个 16 位槽位在校验时分别按零槽处理。
- **代次回收**：`inode_reuse` 递增 `i_generation` 并重新盖章，磁盘上任何旧
  代次 Inode 映像、Extent 节点与目录块立即校验失效。
- **在线改 UUID**：`Superblock::set_uuid_online` 只改 UUID，持久化的
  `metadata_csum_seed` 保持不变，因此所有已盖章元数据无需重算校验和。
- **故障注入引擎**：`FaultEngine` 提供确定性随机位翻转（SplitMix64）、两块
  互换（错位写）、旧块复写（丢失写）与随机载荷生成。

## 目录

- `include/metacsum/`：`crc32c.hpp`（Castagnoli CRC32C）、`endian.hpp`、
  `types.hpp`、`superblock.hpp`、`codec.hpp`、`faults.hpp`
- `src/`：对应实现，编译为静态库 `meta_csum`
- `tests/`：零依赖断言框架与 21 个测试套件，共 7000+ 项检查

## 测试覆盖

- CRC32C 标准向量（`"123456789" -> 0xE3069283`）与独立位级参考实现全长度交叉比对
- 四类元数据块往返编解码、固定小端磁盘布局与尾块魔数
- Inode 全 128 字节 × 8 位穷举位翻转、Extent/位图各 2000 次随机位翻转全部检出
- 同位图/Extent/目录/Inode 互换及跨类型互换 100% 检出
- 旧代次 Inode、Extent、目录残留块复写后全部拦截
- 在线 UUID 变更后块字节不变、校验全部继续通过，异卷种子仍被拒绝
