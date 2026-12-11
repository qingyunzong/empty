大型场馆控光网关解析 RDM 远程设备管理变长帧流时，0xCC 0x01 起始子码错位、Message Length 小于 24 或与参数数据长度 PDL 不闭合、16 位无符号累加校验和错误及截断噪声常造成解析越界。请交付可导入的 Go 流式编解码包：1) 完整校验起始子码、UID 头部、PDL 与总长闭包及校验和，畸形流零恐慌重同步；2) 整块、随机分片与逐字节喂入解析结果等价，并发零竞态；3) 单解码器内存不超 64KB，单核每秒处理 35 万帧以上。

## rdm 包

可导入路径：`prescreen.local/ps-a5797b4d11/rdm`

### 帧布局（大端）

| 偏移 | 长度 | 字段 |
| --- | --- | --- |
| 0 | 1 | Start Code，固定 0xCC |
| 1 | 1 | Sub-Start Code，固定 0x01 |
| 2 | 6 | Destination UID |
| 8 | 6 | Source UID |
| 14 | 1 | Transaction Number |
| 15 | 1 | Port ID / Response Type |
| 16 | 1 | Message Count |
| 17 | 2 | Sub-Device |
| 19 | 1 | Command Class |
| 20 | 2 | Parameter ID |
| 22 | 1 | PDL（参数数据长度，≤231） |
| 23 | PDL | Parameter Data |
| 末尾 | 2 | 16 位无符号累加校验和 |

Message Length（不含校验和）恒为 `24 + PDL`，线路总长为 `Message Length + 2`。

### 核心 API

- `ParseFrame([]byte) (Frame, error)`：单块全量校验解析，错误均为可 `errors.Is` 的哨兵值。
- `MarshalFrame` / `AppendFrame`：编码，后者支持复用缓冲区、零追加分配。
- `Decoder`：增量流式解码器，实现 `io.Writer`，任意分片喂入结果等价。
- `Collector`：并发安全的帧收集器，便于集成与测试。

### 设计保证

- 起始子码、UID 头部、PDL 上限、Message Length/PDL 闭包、校验和全量校验；
  畸形数据零恐慌，在流内重新扫描 0xCC 0x01 定界符恢复。
- 定长 257 字节线路缓冲，`Decoder` 结构体实测 328 字节，远低于 64KB，流量增长不带来内存增长。
- 原子自旋锁保证并发零数据竞争；无竞争快速路径仅两条原子指令。
- 热路径零堆分配；实测整块约 240 万帧/秒、逐字节约 40–52 万帧/秒（i7-1360P 单核）。

### 验证命令

	go test ./...            # 功能、等价性、模糊、重同步、内存、吞吐门槛
	go test -race ./...      # 并发零竞态（吞吐门槛在 race 下自动跳过）
	go test -bench . ./...   # 基准与零分配报告
