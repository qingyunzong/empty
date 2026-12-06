虚拟化宿主机与客户机之间共享目录（QEMU VirtFS / WSL 文件共享）广泛采用 Linux 扩展版 9P 协议 `9P2000.L`：所有消息采用小端序 `[size:4][type:1][tag:2]` 帧头并在多路复用连接上并发流转，客户端通过 `Tversion` 协商最大消息尺寸 `msize`（协商后必须中止所有旧会话并清空全部活跃 `Fid`），通过 `Tattach` 绑定根 `Fid`，随后利用 `Twalk(fid, newfid, nwname, wnames[])` 沿目录树单次原子多跳漫游并克隆新 `Fid`（允许部分成功返回已走通的 `Qid` 数组而不创建 `newfid`，且 `newfid == fid` 时原地替换），并以 `Tclunk` / `Tflush(oldtag)` 释放句柄或取消在途请求。请为虚拟化文件系统网关实现一套可嵌入的 C++17 `9P2000.L` 协议编解码与 `Fid` 状态机引擎（纯标准库，`-Wall -Wextra -Wconversion -Werror`）。实现要点：1）严格实现 `9P2000.L` 二进制消息编解码（涵盖 `Tversion/Rversion`、`Tattach/Rattach`、`Twalk/Rwalk`、`Tlopen/Rlopen`、`Tread/Rread`、`Twrite/Rwrite`、`Tgetattr/Rgetattr`、`Treaddir/Rreaddir`、`Tclunk/Rclunk`、`Tflush/Rflush`、`Tunlinkat` 与 `Rlerror`），精确拦截 `size > msize`、截断变长字符串、`tag` 冲突复用以及越过根目录 `..` 逃逸；2）实现完整的 `Fid` 表生命周期与权限/打开模式隔离：禁止对已打开的 `Fid` 执行 `Twalk`（规范要求返回 `EINVAL`），支持 `newfid == fid` 替换且中途失败时保持原 `fid` 不受破坏，以及文件被 `Tunlinkat` 后已打开的 `Fid` 仍可继续读写直至 `Tclunk`；3）实现 `Tflush(oldtag)` 并发请求取消屏障与 `Treaddir` 游标分页（确保不超过 `count` 字节限制且每条目录项完整不截断）。测试须覆盖多级部分失败 `Twalk`、`newfid == fid` 原地回滚、超 `msize` 截断拦截、`Tversion` 重置清空所有 `Fid` 以及大目录分页无遗漏遍历。

## 实现

纯 C++17 标准库实现，无第三方依赖：

- `include/p9p/protocol.hpp`：小端有界 `Reader` / `Writer`、全部 9P2000.L
  消息结构体与帧级编解码声明、可嵌入的 `p9p::Server` 引擎接口。
- `src/protocol.cpp`：严格二进制编解码。帧尺寸与协商 `msize` 比对、
  声明长度与实际字节一致性、变长字符串截断/NUL 检查、尾部冗余字节检查，
  任何违例抛出 `ProtocolError`。
- `src/server.cpp`：内存目录树 + `Fid` 状态机 + 多路复用标签表。

关键语义：

- `Tversion` 成功后清空全部 `Fid`、在途请求与取消标记；`msize` 取
  `min(客户端提议, 1MiB)`，版本不匹配返回 `unknown`。
- `Twalk` 在临时候选 `Fid` 上逐跳漫游，中途失败不触碰原 `Fid`；
  `newfid != fid` 时返回部分 `Qid` 数组且不创建新句柄，`newfid == fid`
  仅在全部跳数成功时原子替换；对已打开 `Fid` 漫游返回 `EINVAL`。
- 根目录的 `..` 锚定回根本身，命名空间无法向上逃逸。
- `Tunlinkat` 仅摘除目录项并标记 `unlinked`；已打开 `Fid` 持有节点
  共享所有权，读写持续有效直至 `Tclunk`。
- `Tflush(oldtag)` 标记取消后在条件变量上等待受害请求退出在途表
  （取消屏障），异步工作线程可通过 `is_cancelled(token)` 轮询。
- `Treaddir` 游标持久化在 `Fid` 上，按 `min(count, msize-7)` 预算
  整项分页，任何目录项都不会被截断。
- 标签冲突复用直接回 `Rlerror(EINVAL)` 且不影响既有在途请求。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

库目标 `p9p` 与测试目标 `p9p_tests` 均以
`-Wall -Wextra -Wconversion -Wpedantic -Werror` 编译。测试覆盖多级部分
失败漫游、原地回滚、超 `msize`/截断帧/截断字符串拦截、版本重置、
标签复用、flush 取消屏障（多线程）、unlink 后读写、根逃逸拦截与
120 项大目录分页无遗漏遍历。
