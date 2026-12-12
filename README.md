接入代理控制面在多协程并发为多租户建立连接递增活跃计数、释放连接递减计数、强制踢除超限租户并持久化状态期间遭遇强杀时，重启常出现活跃计数负漂移、超限连接未拦截或尾部半写阻断加载。请交付可导入的 Go 持久化连接账本包，确保高并发增减零竞态且绝不突破租户上限，任意崩溃重启后活跃连接集合与计数严格守恒，单核每秒处理 85 万次以上操作。

## 交付物

可导入包 `prescreen.local/ps-18182dff9c/connledger`，详见
[`connledger/README.md`](connledger/README.md)。

```go
import "prescreen.local/ps-18182dff9c/connledger"

l, _ := connledger.Open("/var/lib/connledger", connledger.Config{})
defer l.Close()

_ = l.SetLimit("tenant-a", 10000)
if err := l.Acquire("tenant-a", "conn-1"); errors.Is(err, connledger.ErrLimitExceeded) {
    // 拒绝建连：已达租户上限
}
_ = l.Release("tenant-a", "conn-1")
```

核心 API：`Acquire` / `Release` / `Kick` / `KickTenant` / `EnforceLimit` /
`SetLimit` / `Active` / `Connections` / `Tenants` / `Stats` / `Sync` / `Close`。

验证：`go test ./...`（含 `-race`）覆盖并发守恒、限额不突破、强杀恢复、
尾部半写截断、快照压缩与目录互斥；`go test -bench . ./connledger/` 实测
单核约 110 万 ops/s（默认周期 fsync）至 300 万 ops/s（写缓冲模式）。
