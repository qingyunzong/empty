# objverify

只读的可重定位目标容器结构核验库，面向二进制静态入库引擎嵌入调用。
使用 C++20 编写，零异常、零动态所有权，输入为不可变字节区间，可在多线程中
并发调用。

## 支持容器

- IBM XCOFF64（AIX 64 位 PowerPC，魔数 `0x01F7`，大端）
- ECOFF（MIPS 大/小端、Alpha 小端可重定位对象）

## 核验项

- 文件头几何边界：固定头、辅助/可选头不得越过节表起点与镜像末尾。
- 节表、符号表及各子表按 `偏移 × 记录尺寸` 做 128 位防溢出几何校验。
- 节区数据、重定位表、行号表、符号表、字符串表两两区间不得交叉重叠。
- 字符串表尺寸自洽且以 NUL 收尾；所有长名/符号字符串引用必须落在表内并
  在表内找到零终止符。
- XCOFF64 符号/辅助条目线性遍历带访问位图，辅助计数越界报
  `BadAuxiliaryEntry`，链接回环报 `AuxiliaryCycle`。
- ECOFF FDR 父图（`f_rfd`）做迭代三色 DFS，越界报 `BadSymbolReference`，
  成环报 `SymbolTableCycle`。
- 重定位符号引用闭合：XCOFF64 索引必须命中现有符号（保留 `N_ABS`/`N_DEBUG`
  哨兵除外）；ECOFF 按最高位区分外部/本地符号并分别闭合。

所有多字节解码均经 `BoundedReader` 边界检查，不做未对齐裸指针访问，不依赖
主机字节序，因此在消毒器下不会产生越界读或未定义行为。

## 集成

```cpp
#include "objverify/object_verifier.hpp"

auto report = objverify::verify(bytes, size);
if (!report.ok()) {
  // report.status 为稳定枚举，report.detail 为人类可读说明
}
```

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

默认通过 `-fsanitize=address,undefined` 构建库与测试；可用
`-DOBJVERIFY_ENABLE_SANITIZERS=OFF` 关闭。线程消毒（TSan）需独立构建：

```bash
g++ -std=c++20 -fsanitize=thread -Iinclude -Isrc \
  src/*.cpp tests/test_*.cpp -lpthread -o tsan_tests
```

测试包含合法/畸形固定样例、全长度前缀扫描以及多线程随机变异对抗测试。
