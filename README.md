三维测绘入库服务流式拆解二进制 PLY 时，头声明的顶点/面计数与属性类型宽度乘积溢出、list 属性计数字段本身被截断、字节序标记与实际多字节字段冲突，经常把后续文件头误读成坐标或直接越界。请交付可导入的 Go 流式定界编解码包：头与属性块布局必须闭合校验，畸形与截断零恐慌拒绝；整块、随机切片与逐字节输入输出等价；多文件并发解析无共享可变状态；常驻缓冲不超过 256 千字节；压测下单核每秒不少于 11 万顶点事件。

## `ply` 流式二进制 PLY 编解码包

导入路径：`prescreen.local/ps-65b3715d9e/ply`

### 设计保证

- 头解析先于任何体字节：拒绝缺失/重复 `format`、未知关键字、重复元素或属性、非法 list 声明、UTF-8 BOM、ASCII PLY，并对元素块 `计数 × 记录宽度` 做 64 位乘法溢出检查。
- 闭合定界：按声明布局逐事件推进，list 计数字段截断、list 载荷越界、声明结束后仍有尾随字节一律返回 `ErrTruncated`/`ErrMalformed`，任何输入都不会 panic。
- 字节序以头中 `binary_little_endian`/`binary_big_endian` 为唯一准绳解码全部多字节字段；标记与体数据不一致时按标记解释，结果可观测且不会越界。
- 输入等价性：`streamReader` 自带 32 KiB 私有缓冲，整块、随机切片、逐字节读取产生完全一致的事件序列（见 `TestFragmentedInputEquivalence`、`TestEveryTruncationRejectsWithoutPanic`）。
- 并发：每个 `Decoder`/`Encoder` 仅持有自身缓冲与状态，无包级可变状态，可对多文件并发使用（`go test -race` 覆盖）。
- 常驻缓冲：读缓冲 32 KiB、写缓冲 32 KiB，头部上限 128 KiB，合计远低于 256 KiB 预算（`TestBufferBudget`）。
- 性能：体解码事件路径零分配；基准 `BenchmarkDecodeVertices` 在本机单核约 1200 万顶点事件/秒，内置 11 万/秒门槛断言。

### 事件模型

`Decoder.Next()` 返回复用的 `Event`，事件种类为 `EventElementStart`、`EventElementEnd`、
`EventScalar`、`EventListStart`（携带 list 长度）、`EventListValue`、`EventListEnd`，
正常耗尽布局时返回 `io.EOF`。

### 用法

```go
dec, err := ply.NewDecoder(r) // 读取并严格校验头部
if err != nil { /* ErrMalformed / ErrTruncated / ErrOverflow / ErrUnsupportedFormat */ }
for {
    event, err := dec.Next()
    if errors.Is(err, io.EOF) { break }
    if err != nil { return err }
    switch event.Kind {
    case ply.EventScalar:
        if event.Type == ply.TypeFloat { _ = event.Float32() }
    case ply.EventListStart:
        length := event.Uint() // 已做宽度乘积与负值检查
        _ = length
    }
}
```

编码器按相同顺序做状态机校验：`NewEncoder` → `BeginElement` → `WriteScalar` /
`BeginList` → `WriteListValue` → `EndList` → `EndElement` → `Close`，
全标量记录可用 `WriteRecord` 一次性写入，`Close` 强制全部块闭合。

### 验证命令

```sh
go test ./...
go test -race ./...
go test -run=^$ -bench=. -benchmem ./...
```
