持久有序库允许长时间运行只读区间迭代器跨越多次后台层级合并仍继续访问旧物理段，若合并完成就急于注销关闭物理文件描述符会引发在途读出错崩溃，但迭代器释放后若未及时回收又将造成磁盘与句柄缓慢泄露。请实现可导入的 Go 原子版本视图世代计数、延迟物理文件注销队列与重启孤儿段清扫对账包，在高并发扫描压测与竞态检查下零报错零句柄泄露。

## segreg 段生命周期管理包

导入路径：`prescreen.local/ps-5494315e9e/segreg`

### 三大机制

- 原子版本视图与世代计数：`AcquireView()` 在单调递增的 generation 上对活跃段表做快照，并对快照内每个段做原子引用计数 pin，长迭代器跨合并期间读取始终有效。
- 延迟物理注销队列：合并调用 `Retire`/`InstallMerge` 后旧段仅移出活跃表并入队；reaper 仅在「引用计数归零」且「退役世代低于所有存活视图的世代水位线」双条件满足时才关闭 FD、unlink 文件。后台 reaper（`Options.ReaperInterval`）与每次释放/合并后的 kick 保证及时回收。
- 重启孤儿段清扫对账：`MANIFEST` 记录活跃段、`RETIRE.log`（JSON-lines，fsync）记录待删段；`Open` 与离线 `SweepDir` 扫描目录对账，删除孤儿段、报告缺失段、重放待删日志。所有清单写入走 tmp+fsync+rename 原子替换。

### 典型用法

```go
r, _ := segreg.Open("/var/lib/store", segreg.Options{ReaperInterval: 10 * time.Millisecond})
seg, _ := r.CreateSegment()
seg.WriteAt(data, 0)

view, _ := r.AcquireView() // 长生命周期扫描
_ = r.InstallMerge(seg.ID()) // 并发合并：旧段延迟回收，view 仍可读
// ... view 内段 ReadAt 始终可用 ...
view.Release() // 释放后后台 reaper 自动关闭 FD 并删除文件

report, _ := segreg.SweepDir("/var/lib/store") // 离线/重启对账
r.Close()
```

### 验证

- `go test ./...`：功能、世代水位线、重启对账、FD 计数、高并发压测（24 读协程 × 200 轮合并）。
- `go test -race ./... -count=N`：竞态检查，重复运行零报错；FD 计数通过 `/proc/self/fd` 断言无泄露。
