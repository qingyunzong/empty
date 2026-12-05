写时复制文件系统（OpenZFS 架构）把主数据池的随机写入聚合为按事务组（TXG）批量提交，但为了满足 POSIX `fsync`/`O_SYNC` 的低延迟持久化要求，在主池落盘前先将同步操作记录为意向日志事务（`itx`）并串接进写日志块链表（Log Write Block, `lwb`），可落盘到独立的低延迟 SLOG 设备。请为存储引擎实现一个可嵌入的 C++17 ZIL 事务日志与崩溃回放核心库（仅用标准库，`-Wall -Wextra -Wconversion -Werror`）。要求实现：1）多类型 `itx` 记录（`TX_CREATE`、`TX_WRITE`、`TX_TRUNCATE`、`TX_RENAME`、`TX_UNLINK`、`TX_SETATTR`）及其写数据策略切换：小写入直接内联进日志块（`WR_COPIED`），大写入走间接数据块指针（`WR_INDIRECT`）以避免日志双写放大；2）链式 `lwb` 块校验与预分配下一块指针（`zio_eck` 含魔数、逻辑序列号 `zl_seq`、校验和与下一块地址）：只有当整条链中各块的校验和与连续递增 `zl_seq` 全部验证通过，才视为有效已提交日志；遇到 SLOG 掉电产生的半写撕裂块或陈旧上一代 TXG 残留块时精确截断；3）主池 TXG 推进与幂等回放：每个 `itx` 绑定所属 `txg` 编号，当主池已成功同步 `synced_txg` 后自动跳过并回收 `txg <= synced_txg` 的日志链；崩溃恢复时仅按序重放 `txg > synced_txg` 的有效 `itx` 并保证重复回放幂等。测试须覆盖 `WR_COPIED`/`WR_INDIRECT` 混合提交、SLOG 链尾撕裂截断、部分 TXG 已落盘时的增量回放以及幂等重放验证。

---

## 实现交付

纯标准库 C++17，无第三方依赖。代码布局：

- `include/zil/zil.hpp`：公共 API（记录类型、线格式常量、设备/数据存储抽象、`ZilLog`、`Replayer`、`SimulatedFileSystem`、`ZilEngine`）。
- `src/zil.cpp`：二进制编解码、CRC-32/IEEE、lwb 链扫描/校验/截断、anchor、TXG 回收压缩、回放与引擎门面。
- `tests/test_zil.cpp`：7 个测试套件、215 个断言，覆盖题目要求的全部场景。
- `examples/quickstart.cpp`：可运行的嵌入示例。

## 构建与测试

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
# 或直接运行
./build/zil_tests
./build/zil_quickstart
```

库目标 `zil_core` 为静态库，PUBLIC 包含目录为 `include/`，自身与测试均以
`-Wall -Wextra -Wconversion -Werror` 编译（g++ 15 下零警告）。

## 磁盘格式（模拟 SLOG）

- 设备按 `ZilConfig::block_size`（默认 4096）分块，块地址为块号；块 0 为
  带 CRC 的 `ZilAnchor`（魔数、`generation`、`head/tail_addr`、`head_seq`、
  `next_rec_seq`、`synced_txg`）。
- 每个 lwb 块 = 128B 链头（`ZLWB` 魔数、版本、自地址、`generation`、
  TXG 区间、记录数/已用字节）+ 长度前缀帧编码的 `itx` 记录 + 64B 尾部
  `zio_eck`（`ECK1` 魔数、`zl_seq`、CRC-32、`next_addr`）。
- CRC 覆盖整块且计算时校验和字段按零处理；链遍历要求魔数、CRC、连续
  `zl_seq`、`generation`、块自地址全部通过，否则在首个坏块处停止并精确
  截断（把上一好块的 `next_addr` 改写为 `kInvalidAddr` 并重算 CRC、更新
  anchor、回收坏块地址）。
- `WR_COPIED` 的写数据内联在记录中；`WR_INDIRECT` 只在记录中保存
  `indirect_addr/len/crc`，载荷写入 `IDataStore`，回放时校验 CRC 后取回。
- TXG 回收（`reclaimUpTo`）把 `txg <= synced_txg` 的记录过滤后重打包为
  连续新链并递增 `generation`，使旧一代残留块在后续遍历中被
  `GenerationMismatch` 精确拒绝。

## 恢复与幂等语义

- `ZilLog::recover()` 执行扫描 + 精确截断，返回有效前缀记录；
  `Replayer::replay(records, synced_txg)` 仅按序应用 `txg > synced_txg`
  的记录，并按 `(txg, rec_seq)` 在单个 Replayer 内去重。
- 参考主池 `SimulatedFileSystem` 的每个操作本身幂等（CREATE 已存在同 OID
  则 no-op；WRITE 定点覆盖；RENAME 源消失且目标为同一 OID 则视为已完成；
  UNLINK 缺失即成功；TRUNCATE/SETATTR 重复结果一致），因此换新 Replayer
  甚至重开日志重复回放都收敛到同一状态（`stateChecksum()` 验证）。

## 测试场景映射

- `mixed_copied_indirect`：六类 `itx` 全类型 + 大小阈值切换
  `WR_COPIED/WR_INDIRECT`，校验内联字节、间接指针 CRC 与回放内容。
- `torn_tail_truncation`：`TornTailDevice` 模拟尾块 2048B 半写，断言
  `BadMagic` 截断在块 3、撕裂记录不回放、地址回收后新块完整愈合、
  `zl_seq` 恢复 1..3 连续。
- `stale_generation_residue` / `checksum_corruption_truncation`：手工构造
  上一代有效 CRC 残留块与字节翻转，验证 `GenerationMismatch`/`BadChecksum`
  精确截断。
- `partial_txg_reclaim_incremental` 与 `replay_filters_synced_prefix`：
  部分 TXG 落盘（含回收与不回收两条路径）后，仅增量重放 `txg > 2`。
- `idempotent_replay`：同一 Replayer 二次去重、新 Replayer 同池、全新池、
  崩溃重开后再回放，四种路径状态校验和完全一致。
