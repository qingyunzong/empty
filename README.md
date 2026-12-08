混合存储系统使用只追加写前日志配合行组内删除位图（Deletion Bitmap）来实现只读压缩块的快速行级删除与局部覆盖，但当并发批量删除修改同一位图块且伴随后台块整理与进程掉电重启时，常因位图版本与数据块版本号失步而使已删行意外复现。请为该系统交付可导入的 Go 并发删除位图日志持久化、快照版本隔离及崩溃对齐恢复包，经并发删改与故障注入检验零数据复活，十万行级位图更新耗时低于 50 毫秒。

## 交付物

可导入包位于 [`deletion`](deletion/)（import path
`prescreen.local/ps-df82dcd914/deletion`），提供：

- 只追加、CRC 帧保护、逐条 `fsync` 的删除位图 WAL（`Delete` /
  `DeleteMany` / `DeleteWords`）。
- 不可变时间点快照与读不阻塞写的版本隔离（`Snapshot`、`IsDeleted`、
  `BlockVersion`、`DeletedCount`）。
- 掉电对齐恢复：撕裂尾帧截断、CRC 中段损坏显式报错、块版本严格前进校验。
- 原子 `Checkpoint`：临时文件 + fsync + rename + 目录 fsync，再在同一写锁
  下截断 WAL。
- 故障注入接缝（`Options.OnFault` / `Options.OpenWAL`）与撕裂写包装器。

验证：`go test -race ./...` 全绿；`Test100kDeleteUnder50ms` 实测约 7–11ms
（含 fsync），详见 [`deletion/README.md`](deletion/README.md)。
