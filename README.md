# MPLS-TP PSC 状态机与编解码内核（RFC 6378）

零外部依赖的 C++17 嵌入式实现，覆盖 1:1 双向线性保护的保护状态协调（PSC）
状态机与 PSC 报文大端编解码。库代码不使用动态内存、不依赖 STL 容器或 RTTI，
可直接集成到传输网控制面。

## 目录结构

- `include/mplstp/psc.hpp` — 公共类型、枚举、状态机与编解码接口
- `src/psc_codec.cpp` — 4 字节 PSC 头大端编解码、优先级与字符串工具
- `src/psc_fsm.cpp` — 六大主状态机、4.3.2 节优先级仲裁、WTR/DNR 恢复分支
- `tests/test_psc.cpp` — 零依赖测试：编解码黄金字节、拒收、双端异步仿真
- `CMakeLists.txt` — 静态库 `mplstp_psc` 与 CTest 目标 `psc_tests`

## 六大主状态

`Normal`、`Unavailable`（LO/SF-P）、`Protecting Administrative`（FS/MS）、
`Protecting Failure`（SF-W）、`Wait-to-Restore`（WTR）、`Do-Not-Revert`（DNR）。

## 仲裁优先级（RFC 6378 §4.3.2）

`LO > SF-P > FS > SF-W > MS > WTR > EXER > DNR > NR`

- 本地实时缺陷/命令与远端 PSC 报文统一进入优先级仲裁，输出全局动作、桥接
  （bridge）与选择器（selector）切换。
- 同优先级按 `FPath` 位仲裁；同代码点时本地权威输入优先，避免对端在途回声
  造成倒换震荡。
- 恢复模式：返回式在 SF-W 清除后进 WTR，计时器到期回工作路径，期间再故障
  立即抢占；非返回式进 DNR，需操作员 Clear 协调返回。
- 回声抑制：本端撤销 LO/SF-P 后，对端同缺陷在途帧不再锁存 `Unavailable`；
  独立的真实远端故障仍正常响应。保护缺陷/管理命令的撤销同时支持 PSC
  hold-off 超时老化（`onRemoteTimeout`）。
- EXER 仅协调演练，不移动桥接与选择器。

## PSC 头（RFC 6378 附录 A.2，大端）

| 字节 | 位布局 |
| --- | --- |
| 0 | 3 位 Version（恒为 0）+ 5 位 Request |
| 1 | 2 位 PT + 1 位 Revertive + 1 位 FPath + 4 位 Path |
| 2-3 | 16 位 TLV Length（大端） |

解码拒收：版本非 0、未知 Request、保留 PT/Path、TLV 长度越界或与报文实际
长度不符、空缓冲与缓冲过短。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

测试套件（188 项检查）模拟双端异步收发（带传播延迟与 PSC 序号老化）、
故障优先级抢占、WTR 期间再故障、非返回式 DNR 切换、LO 回声抑制与报文超时。
