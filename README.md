# ELF Core Dump 离线解析与符号化内核库

零第三方依赖、C++17、仅使用标准库的只读 ELF Core Dump 解析库。面向崩溃分析后台：
从原始 `ET_CORE` 字节视图提取线程寄存器、进程文件映射、模块 Build-ID，并将崩溃
指令指针符号化为 `(module_path, build_id, file_relative_offset, symbol, offset)`。

## 构建与测试

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

产物：

- `libcore_dump.a`：可嵌入的静态库。
- `core_dump_tests`：纯标准库断言测试，包含内存中构造的 64 位 ELF Core 夹具。

## 公共接口

```cpp
#include "core_dump/core_dump.hpp"

coredump::ByteView image(bytes, size);          // 只读视图，不拷贝、不拥有内存
coredump::CoreDump core(image);                 // 解析并严格校验，失败抛 ParseError

const auto& threads = core.threads();           // NT_PRSTATUS: TID/信号/full x86-64 regs
const auto& maps = core.file_mappings();        // NT_FILE: 页大小 + 排序无重叠映射
const auto& auxv = core.auxv();                 // NT_AUXV: 关键辅助向量

coredump::SymbolIndex symbols;
symbols.add_module(build_id, {{0x800, 0x40, "crash_handler"}, /* ... */});

auto resolution = core.resolve(ip, symbols);
// resolution.status == ResolutionStatus::Resolved
// resolution.module_path / build_id / file_relative_offset
// resolution.symbol_name / symbol_address / symbol_offset / within_symbol
```

### 解析与校验规则

1. **ELF 基础校验**：仅接受 64 位、小端、`ET_CORE`、`EM_X86_64`。校验
   `e_ehsize`、`e_phentsize`、程序头表范围，以及每个段的 `p_offset + p_filesz`
   不越过映像；`PT_LOAD` 还要求 `p_memsz >= p_filesz`。
2. **PT_NOTE 遍历**：逐条读取 `namesz/descsz/type`，名称与描述按 4 字节对齐。
   名称/描述越界、段尾碎片、缺失 `AT_NULL` 等均抛 `ParseError`。
3. **`NT_PRSTATUS`**：还原 `pr_pid`（TID）、`pr_info.si_signo/si_code`、
   `pr_cursig` 及 x86-64 `elf_gregset_t` 全部 27 个通用寄存器，包括
   `rip/rsp/rbp/rax..r15/orig_rax/cs/eflags/ss/fs_base/gs_base`。
4. **`NT_FILE`**：校验 `count`、24 字节三元组和 NUL 分隔路径列表；路径列表截断
   明确报 `BadFileNote`。结果按 `start` 排序，检测到 `next.start < prev.end`
   的重叠映射时抛 `OverlappingMapping`。
5. **`NT_AUXV`**：解析 `(type, value)` 对并暴露 `AT_PHDR/AT_PHENT/AT_PHNUM`、
   `AT_PAGESZ`、`AT_ENTRY`、`AT_BASE`、`AT_EXECFN`、`AT_HWCAP/HWCAP2` 等常用键。
6. **Build-ID**：对映射起始虚拟地址做有序 `PT_LOAD` 区间二分反查，得到模块
   ELF 头及 `PT_NOTE` 的 Core 文件偏移；只接受名称 `GNU\0`、类型 `3` 的
   `NT_GNU_BUILD_ID`，输出小写十六进制指纹。映射未落盘、非 ELF、无 Build-ID
   分别以 `ModuleStatus` 状态返回，不中断整体解析。
7. **地址符号化**：`FileMappingTable::find` 与 `SymbolIndex::find` 均为
   `O(log n)`。`file_relative_offset = ip - mapping.start + mapping.file_offset`；
   符号地址使用模块文件相对偏移。零长度符号按最近前驱符号匹配并置
   `within_symbol=false`（除非地址恰好等于符号起点）；落在映射空洞中的地址返回
   `ResolutionStatus::Unmapped`。

## 测试夹具

`tests/test_core_dump.cpp` 在内存中构造了一个完整的 64 位小端 Core：

- 两个 `NT_PRSTATUS` 线程（TID 4242/4243，SIGSEGV/SIGILL，独立寄存器组）；
- 五个 `NT_FILE` 映射（乱序输入、相邻映射、未落盘映射、`[stack]`、共享库）；
- `NT_AUXV` 关键向量与可回读的 `AT_EXECFN` 字符串；
- 两个内嵌 ELF 模块，各自带 `GNU\0`/类型 3 的 20 字节 Build-ID；
- 崩溃 IP 落在模块内，验证模块路径、Build-ID、文件相对偏移、最近符号及字节偏移。

负向夹具额外覆盖：note 描述截断、`NT_FILE` 路径列表截断、映射重叠、
`PT_LOAD` 越界、程序头表越界、缺失 `AT_NULL`、空 note 名称，以及非法
magic/class/endian/type/machine 等头部错误。
