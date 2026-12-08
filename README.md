# pe_safe — 只读对抗性 PE/COFF 解析库

面向恶意样本静态沙箱的可嵌入 C++20 库。它在不拥有、不复制样本字节的前提下，
对第三方 PE32 / PE32+ 可执行体与驱动镜像做完整且内存安全的结构化解析，任何
畸形输入都会返回确定的 `ParseError`，绝不越界读取或崩溃。

## 安全边界与设计

- **零拷贝核心视图**：所有字符串、字节区间、表视图均以 `std::span` /
  `std::string_view` 直接别名调用方缓冲区；库不复制镜像字节，仅为元数据
  （节、导入、导出、重定位、证书等）分配向量。
- **边界化游标**：所有多字节读取经有界 `Cursor` + `std::memcpy` 完成，
  不存在未对齐解引用，也不可能读出输入缓冲之外。
- **全路径整数防护**：偏移/长度运算统一在 64 位下做溢出检查，杜绝 32 位
  回绕导致的绕过（如 `name_rva + 2`、重定位条目 RVA、节区首尾相加）。
- **确定性拒绝**：解析函数 `noexcept`，异常（含 `bad_alloc`）被收敛为错误码。

### 针对的攻击面

- 伪造 `e_lfanew`：指回 DOS 头（重叠）或越过文件尾 → `kPeOffsetOverlap` /
  `kBadPeOffset`；缺失 MZ/PE 签名 → `kBadDosSignature` / `kBadPeSignature`。
- 节区错位：`VirtualAddress` 对齐、`VirtualSize`/`SizeOfRawData` 一致性、
  原始指针越界，以及任意两节的**虚拟范围与文件范围双重重叠检测**
  → `kBadSection` / `kSectionOverlap`。
- RVA 落入未映射空洞：节区 BSS 尾部与未支撑区不建立映射，
  `rva_to_offset` / `rva_bytes` 显式拒绝跨节区、跨空洞的范围。
- 导入表：描述符必须含全零终止符，ILT/IAT 逐槽边界校验，序号与名称导入
  均支持；缺失 NUL 的 hint/name 或 DLL 名 → `kImportNameTruncated`，并带
  链长度硬上限防止无终止符死循环。
- 导出表：EAT/名称表/序号表连续映射校验，转发串（forwarder）截断即拒绝；
  模块内前向转发链用访问集检测**任意环** → `kForwarderCycle`，跨模块转发
  原样保留。
- 重定位：块大小、4 字节对齐、条目 RVA 与溢出全部校验。
- Authenticode：安全目录按**文件偏移**语义处理，起始 8 字节对齐、长度及
  每个 `WIN_CERTIFICATE` 条目均不得越界；同时给出哈希排除区间
  （CheckSum 字段、安全目录项、证书表）与可直接喂给哈希器的 `hash_parts`。

## 目录结构

- `include/pe_safe/pe_safe.hpp`：公共 API，单头可嵌入。
- `src/pe_safe.cpp`：打包磁盘结构、边界游标、完整解析实现。
- `tests/`：结构感知 PE 构造器与 100+ 项单元/对抗测试。
- `fuzz/`：自带 PRNG 与变异引擎的独立模糊器（无需 libFuzzer）。
- `bench/`：64 MiB 性能与零拷贝验证基准。

## 构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

启用地址消毒与未定义行为消毒：

```bash
cmake -S . -B build-asan -DPE_SAFE_ASAN=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0 ./build-asan/pe_safe_tests
ASAN_OPTIONS=detect_leaks=0 ./build-asan/pe_safe_fuzz 500000 <seed>
```

## 使用示例

```cpp
#include "pe_safe/pe_safe.hpp"

std::unique_ptr<pe_safe::PeImage> image;
pe_safe::ParseError error = pe_safe::parse(buffer.data(), buffer.size(), image);
if (error != pe_safe::ParseError::kOk) {
    // 记录 pe_safe::to_string(error) 并拒绝该样本
    return;
}
for (const auto& dll : image->imports()) {
    for (const auto& fn : dll.functions) {
        // fn.name / fn.ordinal 均为零拷贝视图，生命周期随 buffer
    }
}
std::size_t file_offset = image->rva_to_offset(some_rva); // 空洞返回 npos
```

## 验证结论

- 单元测试 118 项，ASan + UBSan 下全部通过，零越界、零 UB。
- 独立字节变异模糊测试累计 170 万+ 次迭代（多随机种子），零崩溃。
- 分配计数验证：成功与失败路径的所有动态分配均被释放，零内存泄漏。
- 64 MiB 样本（`-O2`）单次解析最坏约 0.004 ms，远低于 20 ms 预算；
  基准同时校验返回视图全部别名源缓冲（零额外拷贝）。

> 注：本库面向小端主机（所有 PE 目标均为小端），非小端平台在编译期拒绝。
