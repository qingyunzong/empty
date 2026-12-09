列式引擎接入网关流式读取 ClickHouse Native 与 RowBinary 数据块时，遇到超十字节非法 VarUInt 移位编码、LowCardinality 字典规模与索引位宽失配、嵌套数组偏移非单调递增以及总行数声明诱导巨额切片分配等问题。请为该网关提供可导入的 Go 列块流式编解码校验包，保证单字节切片喂入完全等价、严格限制单块内存预算并在竞态扫描下零恐慌、零泄漏。

## 交付内容

- 规范包：`chblock/`，导入路径 `prescreen.local/ps-ae45395211/chblock`；模块根 `alias.go` 同时提供同名兼容导出。
- 入口：`DecodeNative`、`DecodeNativeTCP`、`DecodeRowBinary`、`DecodeRowBinaryWithNamesAndTypes`、`NewNativeBlockStream`，以及对称编码器和 `Validate*` 报告函数。
- 安全边界：严格 10 字节 VarUInt、LowCardinality 字典/位宽/索引校验、递归数组偏移单调性、声明计数与 `Config.MemoryBudget` 预算前置检查。
- 文档：`chblock/README.md` 包含网关集成示例、格式边界和限制说明。
- 测试：`chblock/*_test.go` 覆盖单字节/分块等价、四类畸形输入、预算拒绝、并发竞态和模糊测试。

## 验证命令

```sh
gofmt -w .
go vet ./...
go test ./... -count=1
go test -race ./... -count=1
```
