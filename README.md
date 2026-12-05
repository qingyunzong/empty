容器镜像层打包与虚拟磁盘冷备归档高度依赖 POSIX.1-2001 PAX / USTAR Tar 格式，其中传统 512 字节 USTAR 头存在文件名 100 字节、文件大小 8 GiB（11 位八进制）等硬限制，必须借助 PAX 扩展头（`typeflag='x'` 单文件扩展与 `'g'` 全局扩展）以及 `GNU.sparse.major=1, minor=0` 稀疏文件空洞映射来高效归档超大稀疏磁盘镜像。请用 Go 标准库实现一套可嵌入镜像备份服务的 Tar PAX/USTAR 与稀疏文件流式编解码包（不得直接调用 `archive/tar` 充当底层实现）。实现要点：1）严格按 512 字节块对齐编解码 USTAR 头（含八进制与 GNU Base-256 二进制大数扩展、带符号/无符号双重校验和兼容、以及归档末尾双全零 512 字节 EOF 块识别）；2）完整实现 PAX 扩展头键值对编解码（格式 `<total_len> <key>=<value>
`，精确处理 `<total_len>` 自身十进制位数进位边界如 99 -> 100 的不动点求解）：支持超长 `path`/`linkpath`、`size`、`uid/gid`、纳秒级 `mtime/atime/ctime`、`SCHILY.xattr.*` 扩展属性，以及 `'g'` 全局 PAX 头对后续全部条目的继承与被 `'x'` 局部头覆盖语义；3）完整实现 PAX Sparse 1.0 格式（`GNU.sparse.name`、`GNU.sparse.realsize` 及数据区前置的稀疏偏移/长度段映射表）：打包时自动扫描跳过大段零空洞仅存储非零数据段，解包时提供按逻辑偏移随机读取或流式补零还原，且严格拦截空洞越界、重叠区间与路径穿越（`../` 或绝对路径越狱）。测试须覆盖超 100 字节多字节 UTF-8 路径、超 8 GiB 虚拟大稀疏文件打包还原、全局/局部 PAX 继承覆盖以及路径穿越拦截。

---

## 实现入口

自研包位于 `tarx/`（包名 `tarx`，仅使用 Go 标准库，不导入 `archive/tar`），覆盖 USTAR/PAX、Base-256、双校验和、全局/局部 PAX、PAX Sparse 1.0、随机/流式稀疏还原与安全解压。使用说明见 `tarx/README.md`，CLI 位于 `cmd/tarx`。

验证：

```sh
go test ./... -count=1
go vet ./...
go run ./cmd/tarx pack -o disk.tar /path/to/disk.img
```
