# gvkernel — 嵌入式 GVariant 风格序列化与零拷贝校验内核（C++17，仅标准库）

面向消息中间件的二进制 IPC 内核：完整的 GVariant 类型签名解析、
按自然对齐的规范构包、逆序自适应宽度帧偏移表、任意字节切片上的
`O(1)` 零拷贝成员访问，以及面向不可信输入的严格 Normal Form 校验。

- 语言标准：C++17；运行期与构建期均**只依赖 C++ 标准库**（无第三方头/库）。
- 零拷贝：访问器只持有调用方缓冲的 `ByteSpan` 与类型指针，不反序列化、
  不复制成员字节；所有读操作均带边界检查。
- 安全：所有偏移/长度先校验后解引用；4000 组随机变异 fuzz 与
  AddressSanitizer + UndefinedBehaviorSanitizer 下全量测试通过。
- 可验证：36 个测试用例、数百条断言，覆盖全类型往返、1/2/4 字节偏移
  宽度跃迁点与 20 余类非规范载荷拦截；固定布局字节与本机 GLib
  `libglib-2.0` 的 GVariant 序列化结果逐字节一致。

## 目录结构

```
CMakeLists.txt            # 构建 gvkernel 静态库、gv_tests(ctest)、gv_demo
include/gv/common.hpp     # ErrorCode、ByteSpan、LE 读写、对齐/宽度选择(constexpr)
include/gv/type.hpp       # Type 类型树、签名解析 API、对齐/定长推导
include/gv/value.hpp      # Value 动态值树、pack/validate/decode API 与选项
include/gv/reader.hpp     # Reader/ArrayReader/TupleReader/MaybeReader/VariantReader
include/gv/gv.hpp         # 统一 umbrella 头
src/gv_common.cpp         # UTF-8/对象路径校验、hex
src/gv_type.cpp           # 递归下降签名解析器与类型属性推导
src/gv_codec.cpp          # 构包器、Value 相等性、物化解码
src/gv_validate.cpp       # 帧几何解析探针与递归 Normal Form 校验器
src/gv_reader.cpp         # 零拷贝 O(1) 访问器实现
tests/                    # 自研极简注册式测试框架 + 5 个测试文件
examples/demo.cpp         # a{sv} 总线消息端到端示例
tools/glib_oracle.py      # 开发期用 libglib 交叉核对固定布局字节的参考脚本
```

## 快速开始

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure   # 36 个用例全部通过
./build/gv_demo                              # 打印 a{sv} 报文 hex、校验与零拷贝读取
```

在自己的工程中使用：把 `include/` 加入包含路径，链接静态库 `gvkernel`
（或直接编译 `src/*.cpp`），无需任何外部依赖。

### 最小用法

```cpp
#include "gv/gv.hpp"
using namespace gv;

// 1) 构图期解析签名（同时得到自然对齐与是否定长）
ParseResult t = parse_type("a{sv}");

// 2) 构包：按类型写入对齐填充与逆序帧偏移表
Value msg = Value::array({
    Value::dict_entry(Value::string("n"), Value::variant("u", Value::uint32(42))),
});
std::vector<uint8_t> wire = pack("a{sv}", msg);

// 3) 严格校验不可信字节切片
ValidationReport rep = validate(ByteSpan(wire), t.type);
if (!rep.ok) { /* rep.code / rep.message / rep.path */ }

// 4) 零拷贝 O(1) 索引访问（调用方保证 wire 存活）
Reader root(ByteSpan(wire), t.type);
ArrayReader dict = root.array();
VariantReader v = dict.at(0).tuple().at(1).variant();
std::uint32_t n = 0;
v.value().read_u32(n);  // n == 42，数据仍在原缓冲内

// 5) 或一次性物化为本库 Value 树（内部先严格校验）
DecodeResult out = decode_value(ByteSpan(wire), t.type);
```

## 线格式规范（本内核的规范方言）

整体沿用 GVariant 的二进制约定：小端标量、按自然对齐插入**全零填充**、
字符串以 `\0` 结尾、变体为 `值体 + 0x00 + 内层签名`。本框架方言在
帧表组织上做了明确的正则化（见“与标准 GVariant 的异同”）。

### 标量与对齐

| 签名 | 类型 | 字节数 | 自然对齐 | 编码 |
|---|---|---:|---:|---|
| `b` | 布尔 | 1 | 1 | 规范形式仅允许 `0x00`/`0x01` |
| `y` | 字节 | 1 | 1 | 原始字节 |
| `n`/`q` | int16/uint16 | 2 | 2 | 小端 |
| `i`/`u` | int32/uint32 | 4 | 4 | 小端 |
| `x`/`t`/`d` | int64/uint64/double | 8 | 8 | 小端；double 为 IEEE-754 |
| `s` | UTF-8 字符串 | 变长 | 1 | 内容 + 一个结尾 `NUL`，内容不含 NUL，严格 UTF-8 |
| `o` | 对象路径 | 变长 | 1 | 同 `s`，并校验 D-Bus 对象路径语法 |
| `g` | 类型签名 | 变长 | 1 | 同 `s`，去 NUL 后必须是合法单一类型签名 |
| `v` | 自描述变体 | 变长 | 1 | `内层值体` + `0x00` + `内层类型签名`（签名无尾 NUL） |

复合类型对齐在构图期精确推导：

- `mT`：对齐 = `align(T)`；本方言中 `mT` 恒为变长——`nothing` 编码为
  **0 字节**，`some(T)` 编码为 `T` 的线格式（与本机 GLib 行为一致，
  见 `tools/glib_oracle.py` 输出 `m i none: len=0`）。
- `aT`：对齐 = `align(T)`；数组类型本身恒变长（元素个数是数据）。
  `T` 定长时元素按 `T.fixed_size` 紧密步进、无帧表；`T` 变长时带帧表。
- `(T1…Tn)`：对齐 = 各成员对齐最大值；成员依次按
  `start = align_up(cursor, align(Ti))` 放置，间隙为零填充。
  全定长元组的总大小 = `align_up(最后成员末端, 元组对齐)`，尾部填充亦为零。
  空元组 `()` 沿用 GVariant 单元约定，占 1 个规范零字节。
- `{KV}`：字典项等价于两成员元组 `(K,V)`，对齐取键 `K` 的对齐。

### 逆序自适应帧偏移表

对**变长数组**（元素类型变长）以及**含至少一个变长成员的元组/字典项**，
成员区之后追加帧偏移表：

```
┌──────────────────────────────┬─────────────────────────────────────┐
│ 成员区 B（按对齐放置，填充为0）│ 帧表：k 个宽度 w 的无符号小端偏移     │
└──────────────────────────────┴─────────────────────────────────────┘
0                             B=S-k·w                              S
```

- 第 `j` 个逻辑变长成员的末端边界记为 `E_j`（相对容器起点，指向其最后一个
  内容字节之后），满足 `0 ≤ E_0 ≤ E_1 ≤ … ≤ E_{k-1} ≤ B`。
- 帧表按**逻辑成员逆序**追加：文件中第 0 个表项（位于 `B`）为 `E_{k-1}`，
  最后一个表项（位于 `S-w`）为 `E_0`。等价地，逻辑成员 `j` 的偏移存放在
  尾相对槽位 `S-(j+1)·w`，因此 `ArrayReader::at(i)` 只需常数次有界读。
- 宽度 `w ∈ {1,2,4,8}` 取“能引用容器全部字节边界的最小宽度”，按容器
  总字节数 `S` 的阈值选择：
  `S ≤ 255 → 1`；`S ≤ 65535 → 2`；`S ≤ 2^32-1 → 4`；否则 `8`。
  由于表本身占 `k·w` 字节，构包器按规范要求做**试错定点**
  （`choose_frame_width(B,k)`：依次尝试 1/2/4/8，取使
  `S=B+k·w` 恰好被 `w` 覆盖的最小宽度），与 GVariant 规范的
  “trial and error”一致。
- 变长数组的 `k` 不在线中显式存储：逆序表首项 `E_{k-1}` 恰等于表基址
  `B=S-k·w`，构成自锚点；校验器据此线性解析几何（校验本身必须线性扫描
  全部字节）。元组/字典的 `k` 由签名静态确定（变长成员数）。

示例：`as` 取值 `["a","bb","ccc"]` 的规范字节为

```
61 00  62 62 00  63 63 63 00  09 05 02
└ "a\0" ┘ └ "bb\0"┘ └ "ccc\0" ┘  └ 逆序帧表 E2=9,E1=5,E0=2
```

（标准 GVariant 同一载荷的前 9 字节相同，帧表为正序自锚 `02 05 09`；
本内核的逆序表即其表项字序反转，测试同时断言正序表会被严格校验拒绝。）

### 变体 `v`

```
[内层值按其类型编码的字节体] [0x00 分隔符] [内层类型签名字节]
```

签名为尾部连续的语法字符段，其前一字节必须是分隔 `NUL`；由此可确定性
切分（签名不含 NUL）。嵌套变体深度受 `ValidateOptions::max_variant_depth`
限制（默认 32），结构递归深度默认上限 256。

### Normal Form 严格校验清单

`validate()` 对任意切片递归执行，任一不满足即返回带 `ErrorCode`、
人类可读信息与路径（如 `root[3]/m1/v<as>`）的报告：

1. 签名合法且无多余字符；`g` 载荷内容是合法签名；变体内层签名合法。
2. 定长标量/复合的长度精确匹配；所有读在切片边界内。
3. 布尔字节仅为 `0/1`。
4. `s/o/g` 必须以结尾 `NUL` 终止、内容无嵌入 NUL；`s` 严格 UTF-8；
   `o` 符合对象路径语法。
5. 所有对齐填充字节（成员间与定长元组尾部）必须为 `0`。
6. 定长数组长度必须是元素定长步长的整数倍。
7. 帧表完整不截断；每个 `E_j` 不越出成员区；逻辑末端单调非降。
8. 帧几何可自洽解析（数组锚点/整数表项数），成员布局末端与表基址吻合。
9. **尾偏移宽度规范**：解析出的实际宽度必须等于由 `(B,k)` 试错得到的
   最小规范宽度（同时满足 `w = offset_width_for_size(S)`）；对用更宽/
   更窄表重编码的“自相矛盾尾宽”载荷返回 `WidthContradiction`。
10. 变体切分正确、嵌套变体深度与总递归深度不超限。

校验器会对四种候选宽度做几何探针并完整走查；仅当存在全一致解释且
宽度满足最小性时判为规范。任何畸形输入都不会导致越界读或崩溃。

## 与标准 GVariant 的异同

相同（经本机 GLib 字节级交叉核对）：小端标量、`1/2/4/8` 自然对齐与零
填充、定长元组尾部对齐填充、字符串/对象路径/签名的 NUL 终止、
`mT` 的 0 字节 nothing 语义、变体 `体+\0+签名` 布局、按容器总字节数
选择 `1/2/4`（本内核扩展到 `8`）帧宽、试错选宽。

刻意的方言正则化（题目明确要求）：

- 帧偏移表按**逆序**追加并采用尾相对槽位；标准 GVariant 为正序表且以
  末项自锚。
- 元组/字典的**每个**变长成员都有帧槽（题目所述“各变长成员末端偏移”）；
  标准 GVariant 对元组“除最后一个变长成员外”才放偏移。
- 帧宽显式支持 8 字节档（阈值 `2^32-1` 之上）。

因此本内核产物与 GLib 的线格式在含帧容器上不逐字节互通（无帧的固定
布局部分完全相同）；本仓库自带的严格校验只接受上述逆序规范方言。

## 测试覆盖（`ctest` / `./build/gv_tests`）

36 个注册用例全部通过；关键覆盖：

- **全类型往返**：`b y n q i u x t d s o g v` 全部标量边界值（含
  int 极值、NaN 位等价、中文/emoji UTF-8）；`mT` 的 none/some/嵌套/
  数组；`aT` 定长/变长/嵌套/空数组；元组与 `{KV}`（含 `a{sv}` 总线
  消息、`a{ui}` 定长字典数组、`((si)(db))`、`aas` 嵌套数组）；
  13 层嵌套变体链。
- **GLib 黄金字节**：标量与所有定长复合的构包结果与 libglib 输出逐字节
  相同（`tests/test_codec.cpp`）。
- **宽度跃迁点**：`offset_width_for_size`/`choose_frame_width` 的
  `255/256`、`65535/65536`、`2^32-1/2^32` 边界 `static_assert` 与
  运行期断言；真实载荷精确构造 `S=255`（1 字节表）、`B+k=256` 翻到
  2 字节、`S=65535`（2 字节表上限）、`B+2k=65536` 翻到 4 字节
  （`S=66048`，u32 锚点/槽位字节断言 + 全量往返）；8 字节档覆盖
  constexpr 选择与 LE 编解码路径（超过 4GiB 的真实载荷无法在测试中分配）。
- **非规范拦截（20 余类）**：非法签名/签名深度炸弹、截断标量、非法布尔、
  缺 NUL/嵌入 NUL/非法 UTF-8/非法对象路径/非法 `g` 签名、非零填充
  （成员间/尾部/嵌套）、帧偏移越界、非单调偏移、锚点损坏、帧表截断、
  尾宽矛盾（过宽与过窄两个方向）、变体切分失败、变体内层签名非法、
  变体深度超限（默认与自定义）、定长数组步长不整除、正序 GVariant
  表被拒，以及 4000 组确定性随机字节 × 28 种签名的 fuzz（含访问器
  越界几何）无崩溃。
- **零拷贝**：断言 `read_string()` 的 `string_view` 指针落在原线缓冲
  区间内；任意子切片/嵌入缓冲上的访问；越界索引返回空 `Reader`。

额外验证：

```bash
# 警告：-Wall -Wextra -Wpedantic -Wshadow 下零警告
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release && cmake --build build-rel
#  sanitizer（在支持 ptrace 的环境中还可开启 LeakSanitizer）
cmake -S . -B build-asan -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1"
cmake --build build-asan && ASAN_OPTIONS=detect_leaks=0 ./build-asan/gv_tests
```

## 设计说明

- 内核分为四层：`type`（签名/类型属性）→ `value`+`codec`（构包/物化）
  → `validate`（严格判定）→ `reader`（零拷贝 O(1) 索引）。
- 所有多字节整数经逐字节小端拼装/读取，不依赖主机字节序、不做未对齐
  解引用；`ByteSpan` 的每个访问都先做区间检查。
- 校验器内部用 `Reject` 携带错误码，公共 `validate()` 捕获并返回
  `ValidationReport`；构包错误以 `PackError`/`PackResult` 形式给出
  （值树与签名不匹配属于调用方错误）。
- 无全局可变内核状态（测试注册表除外），解析后的 `Type` 可跨线程只读
  共享；`ByteSpan`/`Reader` 为持有外部缓冲指针的轻量单线程句柄。

## 依赖

仅使用 C++17 标准库。`tools/glib_oracle.py` 仅为开发期交叉核对工具，
通过 ctypes 调用本机 GLib，不参与内核构建与测试。
