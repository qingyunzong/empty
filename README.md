# SPIR-V Validator

面向计算着色器编译前端的 C++20、只读、流式 SPIR-V 二进制结构核验库。它以
`std::span<const std::byte>` 接收外部模块，不构造 IR、不接管所有权，默认不分配
整模组缓冲；仅在出现 Result ID 时分配一个稀疏哈希表来检查 SSA 唯一性。

## 校验范围

- 识别 `0x07230203` 的 little-endian 与 big-endian 模块，所有头字段和指令字统一归一化。
- 检查 5 字头、4 字节对齐、magic、SPIR-V 1.0–1.6 版本、schema 和 `Bound != 0`。
- 检查每条指令的 16 位 `WordCount != 0`，并保证 `cursor + WordCount` 不越过模组尾部。
- 每条指令的声明长度必须恰好覆盖到下一条指令或模组末尾，不存在零长死循环或尾随半条指令。
- 对 `OpName`、`OpMemberName`、`OpString`、`OpSource`、`OpEntryPoint`、`OpExtension`、
  `OpExtInstImport`、`OpTypeOpaque`、`OpModuleProcessed` 及 LinkageAttributes 等字面串检查：
  必须存在 NUL、终止字剩余字节必须为 0、内容必须是合法 UTF-8。
- 检查内置核心 SPIR-V 1.0–1.6 表及少量常用扩展中的 Result ID：非 0、严格小于 `Bound`，
  且模块级唯一。
- 可选 visitor 在单条指令通过上述检查后收到只读 `InstructionView`；返回 `false` 可中止。
- 所有失败以 `ValidationResult::diagnostic` 返回，不抛出异常；畸形输入不会造成越界读取。

语义正确性（类型、支配关系、控制流、装饰合法性、完整操作数语法）不在本库范围内；本库目标是
在把外部二进制交给后端前，先消掉会导致解析器崩溃的结构性问题。未识别的扩展 opcode 不会被
猜测 Result ID 位置（避免误报），因此若模块启用新扩展，应将对应结果位置补入内置表后再接入。

## 集成

```cpp
#include "spirv_validator/spirv_validator.hpp"

std::vector<std::byte> bytes = read_external_spirv_module();

const auto result = spirv_validator::validate(bytes);
if (!result.ok()) {
  std::cerr << spirv_validator::to_string(result.diagnostic.code)
            << " at word " << result.diagnostic.word_offset
            << ", opcode " << result.diagnostic.opcode
            << ", id " << result.diagnostic.id << '\n';
  return false;
}

// Header: version/generator/bound/endianness, instruction_count.
```

流式消费示例：

```cpp
struct FrontEnd {
  void accept(const spirv_validator::InstructionView& inst) {
    for (std::uint32_t i = 0; i < inst.operand_count(); ++i) {
      consume(inst.operand(i));  // 已按宿主字节序归一化
    }
  }
};

bool on_instruction(void* context,
                    const spirv_validator::InstructionView& inst) {
  static_cast<FrontEnd*>(context)->accept(inst);
  return true;
}

const auto checked = spirv_validator::validate(
    bytes, {}, {&front_end, &on_instruction});
```

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/spirv_validator_bench
```

消毒器构建：

```sh
cmake -S . -B build-san -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DSPIRV_VALIDATOR_SANITIZERS=address,undefined
cmake --build build-san -j
ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
ctest --test-dir build-san --output-on-failure

ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
./build-san/spirv_validator_bench
```

受限容器可能禁止 LeakSanitizer 所需的 ptrace，因此复现命令显式关闭 LSan；ASan 的越界/UAF
检查与 UBSan 仍开启。测试包含大端/小端模块、所有目标崩溃形态、边界 ID、重复 SSA 定义和
2 万次随机畸形模块。

## 吞吐

基准默认准备 200 万条指令，单核取 3 次最佳值。任一路径低于
`1,000,000 instructions/s` 时进程返回非 0：

```text
OpNop streaming                  306.926 M instructions/s
OpUndef + SSA uniqueness          15.961 M instructions/s
```

数值会随机器变化；带 Result ID 与稀疏哈希唯一性检查的路径仍保留约 15 倍余量。
