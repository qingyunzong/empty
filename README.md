# wasmval

A dependency-free C++17 WebAssembly function-body decoder and single-pass stack
type validator. The library uses only the C++ standard library and builds with
`-Wall -Wextra -Wconversion -Werror`.

## Features

- Signed/unsigned LEB128 decoding for `u32`, `u64`, `s32`, and `s64`.
- One-pass opcode decoding for the core control, parameter, variable, memory,
  constant, comparison, arithmetic, conversion, reinterpretation, and
  sign-extension instruction sets.
- Multi-value block types encoded as either a value type or a type-section index.
- `block`, `loop`, `if/else/end`, `br`, `br_if`, `br_table`, `return`,
  `call`, and `call_indirect`.
- `drop`, untyped `select`, and typed `select t*`.
- Local/global access, mutable-global checks, memory load/store alignment and
  memory-index checks, and `memory.size`/`memory.grow`.
- `table.get`/`table.set` for modules that use a funcref or externref table.
- The specification-style `value stack + control stack` state machine with
  frame heights and stack polymorphism.

The validator intentionally rejects unsupported proposal opcodes instead of
silently treating them as valid.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/wasmval_tests
```

The CTest target runs the comprehensive C++ test executable. A small module
checker is also built:

```sh
./build/wasmval_tool path/to/module.wasm
```

`wasmval_tool` parses the type, import, function, table, memory, global, and
code sections needed to construct `ModuleContext`, then validates every defined
function body.

## Embedding API

```cpp
#include "wasmval/validator.hpp"

wasmval::FuncType signature{
    {wasmval::Type::I32},
    {wasmval::Type::I32},
};

wasmval::ModuleContext module;
module.memories.push_back(wasmval::MemoryType{1, false, 0});

// body contains the local-declaration vector followed by instructions and end.
wasmval::ValidationReport report =
    wasmval::validateFunctionBody(body_view, signature, module);

if (!report) {
    // report.offset is the opcode offset inside the instruction stream.
    std::cerr << report.offset << ": " << report.message << '\n';
}
```

For an already-decoded instruction sequence, use:

```cpp
std::vector<wasmval::Type> declared_locals = {wasmval::Type::I32};
auto report = wasmval::validateInstructions(
    code_view, signature, declared_locals, module);
```

`declared_locals` contains locals after the function parameters; parameter
types are taken from `FuncType::params` and occupy local indices `0..params.size()-1`.

## Validation model

- Each control frame records its kind, start/parameter types, end/result types,
  branch-label types, operand-stack height, and unreachable flag.
- A `block` or `if` label uses the block result types. A `loop` label uses the
  block parameter types because `br` to a loop restarts the loop iteration.
- An `if` without `else` requires its parameter and result type sequences to be
  identical; the false path preserves the incoming parameter stack.
- Every target of `br_table`, including the default target, must have identical
  label type sequences.
- `unreachable`, `br`, `br_table`, and `return` mark the current frame
  unreachable and purge its owned operand values back to the frame height.
- In an unreachable frame, a missing operand is treated as `Unknown` and may
  match an expected type. A concrete stack entry is still checked exactly, so
  `unreachable; i32.const 0; i64.add` is rejected.
- Frame heights prevent instructions or branch/end checking from popping values
  owned by an outer frame. Multi-value block parameters are consumed at the
  block boundary and become the initial owned stack segment of the new frame.

## Memory safety note

Validation checks memarg decoding, memory-index presence, and alignment hints
against the instruction's natural alignment. Dynamic linear-memory bounds are a
runtime/trap concern because memory can grow; `memoryAccessInBounds` is provided
for embedders that implement an execution-time bounds check.

## Tests

`tests/test_validator.cpp` contains LEB boundary tests, decoder immediate
tests, and positive/negative stack cases including:

- Multi-value nested `block` and parameter/result-distinct `loop`.
- Consistent and inconsistent `br_table` label signatures.
- Bare and explicit polymorphic `select`/typed `select`.
- Dead-code explicit type conflicts.
- Reachable and nested-frame stack underflow.
- Frame-height isolation across outer and inner blocks.
- Locals, globals, calls, `call_indirect`, memory operations, and numeric
  type mismatches.

During development, the library and `wasmval_tool` were also differentially
checked against WABT `wat2wasm`/`wasm-validate` on curated and generated WAT
modules, including invalid polymorphic boundary cases.
