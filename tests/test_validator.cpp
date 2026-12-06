#include "wasmval/instruction.hpp"
#include "wasmval/opcode.hpp"
#include "wasmval/reader.hpp"
#include "wasmval/types.hpp"
#include "wasmval/validator.hpp"

#include "wasm_builder.hpp"

#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

using namespace wasmval;
using namespace wasmval_test;

namespace {

int g_check_count = 0;
int g_failure_count = 0;

void recordCheck(bool condition, const char* expression, const char* file, int line) {
    ++g_check_count;
    if (!condition) {
        ++g_failure_count;
        std::cerr << file << ':' << line << " CHECK failed: " << expression << '\n';
    }
}

#define CHECK(condition) \
    recordCheck(static_cast<bool>(condition), #condition, __FILE__, __LINE__)

ValidationReport expectValid(const std::vector<std::uint8_t>& code,
                             const FuncType& signature,
                             const ModuleContext& module,
                             const std::vector<Type>& declaredLocals = {}) {
    const ByteView view(code.data(), code.size());
    ValidationReport report =
        validateInstructions(view, signature, declaredLocals, module);
    CHECK(report.valid);
    if (!report.valid) {
        std::cerr << "expected valid code but got error at " << report.offset
                  << ": " << report.message << '\n';
    }
    return report;
}

ValidationReport expectValid(const CodeBuilder& builder,
                             const FuncType& signature,
                             const ModuleContext& module,
                             const std::vector<Type>& declaredLocals = {}) {
    return expectValid(builder.data(), signature, module, declaredLocals);
}

ValidationReport expectInvalid(const std::vector<std::uint8_t>& code,
                               const FuncType& signature,
                               const ModuleContext& module,
                               const std::vector<Type>& declaredLocals = {}) {
    const ByteView view(code.data(), code.size());
    ValidationReport report =
        validateInstructions(view, signature, declaredLocals, module);
    CHECK(!report.valid);
    if (report.valid) {
        std::cerr << "expected invalid code but validation succeeded\n";
    }
    return report;
}

ValidationReport expectInvalid(const CodeBuilder& builder,
                               const FuncType& signature,
                               const ModuleContext& module,
                               const std::vector<Type>& declaredLocals = {}) {
    return expectInvalid(builder.data(), signature, module, declaredLocals);
}

void expectErrorMessage(const CodeBuilder& builder,
                        const FuncType& signature,
                        const ModuleContext& module,
                        const std::string& fragment,
                        const std::vector<Type>& declaredLocals = {}) {
    ValidationReport report = expectInvalid(builder, signature, module, declaredLocals);
    CHECK(report.message.find(fragment) != std::string::npos);
    if (report.message.find(fragment) == std::string::npos) {
        std::cerr << "error message '" << report.message << "' does not contain '"
                  << fragment << "'\n";
    }
}

ModuleContext makeControlModule() {
    ModuleContext module;
    module.types.push_back(FuncType{{Type::I32}, {Type::I32}});
    module.types.push_back(FuncType{{Type::I32, Type::I64}, {Type::F32}});
    module.types.push_back(FuncType{{Type::I32}, {Type::I64}});
    module.functions.push_back(FuncType{{}, {Type::I32}});
    module.functions.push_back(FuncType{{Type::I32, Type::I64}, {Type::F64}});
    module.memories.push_back(MemoryType{1, false, 0});
    module.tables.push_back(TableType{Type::FuncRef, 0, false, 0});
    module.globals.push_back(GlobalType{Type::I32, true});
    module.globals.push_back(GlobalType{Type::I64, false});
    module.globals.push_back(GlobalType{Type::I64, true});
    return module;
}

void testLeb128Decoding() {
    {
        const std::vector<std::uint8_t> bytes = {0x2A};
        Reader reader(bytes.data(), bytes.size());
        std::uint32_t value = 0;
        CHECK(reader.readU32Leb128(value));
        CHECK(value == 42U);
        CHECK(reader.ok());
    }
    {
        const std::vector<std::uint8_t> bytes = {0xFF, 0xFF, 0xFF, 0xFF, 0x0F};
        Reader reader(bytes.data(), bytes.size());
        std::uint32_t value = 0;
        CHECK(reader.readU32Leb128(value));
        CHECK(value == std::numeric_limits<std::uint32_t>::max());
    }
    {
        std::vector<std::uint8_t> bytes(9, 0xFF);
        bytes.push_back(0x01);
        Reader reader(bytes.data(), bytes.size());
        std::uint64_t value = 0;
        CHECK(reader.readU64Leb128(value));
        CHECK(value == std::numeric_limits<std::uint64_t>::max());
    }
    {
        const std::vector<std::uint8_t> bytes = {0x7F};
        Reader reader(bytes.data(), bytes.size());
        std::int32_t value = 0;
        CHECK(reader.readS32Leb128(value));
        CHECK(value == -1);
    }
    {
        const std::vector<std::uint8_t> bytes = {0x40};
        Reader reader(bytes.data(), bytes.size());
        std::int64_t value = 0;
        CHECK(reader.readS64Leb128(value));
        CHECK(value == -64);
    }
    {
        const std::vector<std::uint8_t> bytes = {0xFF, 0xFF, 0xFF, 0xFF, 0x07};
        Reader reader(bytes.data(), bytes.size());
        std::int32_t value = 0;
        CHECK(reader.readS32Leb128(value));
        CHECK(value == std::numeric_limits<std::int32_t>::max());
    }
    {
        const std::vector<std::uint8_t> bytes = {0x80, 0x80, 0x80, 0x80, 0x78};
        Reader reader(bytes.data(), bytes.size());
        std::int32_t value = 0;
        CHECK(reader.readS32Leb128(value));
        CHECK(value == std::numeric_limits<std::int32_t>::min());
    }
    {
        std::vector<std::uint8_t> bytes;
        appendSleb128(bytes, std::numeric_limits<std::int64_t>::max());
        Reader reader(bytes.data(), bytes.size());
        std::int64_t value = 0;
        CHECK(reader.readS64Leb128(value));
        CHECK(value == std::numeric_limits<std::int64_t>::max());
    }
    {
        std::vector<std::uint8_t> truncated = {0x80};
        Reader reader(truncated.data(), truncated.size());
        std::uint32_t value = 0;
        CHECK(!reader.readU32Leb128(value));
        CHECK(!reader.ok());
    }
    {
        const std::vector<std::uint8_t> overflow = {0xFF, 0xFF, 0xFF, 0xFF, 0x10};
        Reader reader(overflow.data(), overflow.size());
        std::uint32_t value = 0;
        CHECK(!reader.readU32Leb128(value));
    }
}

void testInstructionDecoder() {
    InstructionDecoder decoder;
    Instruction instruction;

    {
        const std::vector<std::uint8_t> bytes = {0x02, 0x01};
        Reader reader(bytes.data(), bytes.size());
        CHECK(decoder.decode(reader, instruction));
        CHECK(instruction.opcode == Opcode::Block);
        CHECK(instruction.block_type.kind == BlockType::Kind::TypeIndex);
        CHECK(instruction.block_type.type_index == 1U);
        CHECK(instruction.offset == 0U);
    }
    {
        const std::vector<std::uint8_t> bytes = {0x02, 0x7F};
        Reader reader(bytes.data(), bytes.size());
        CHECK(decoder.decode(reader, instruction));
        CHECK(instruction.block_type.kind == BlockType::Kind::Value);
        CHECK(instruction.block_type.value == Type::I32);
    }
    {
        const std::vector<std::uint8_t> bytes = {0x02, 0x40};
        Reader reader(bytes.data(), bytes.size());
        CHECK(decoder.decode(reader, instruction));
        CHECK(instruction.block_type.kind == BlockType::Kind::Empty);
    }
    {
        const std::vector<std::uint8_t> bytes = {0x0E, 0x02, 0x00, 0x01, 0x02};
        Reader reader(bytes.data(), bytes.size());
        CHECK(decoder.decode(reader, instruction));
        CHECK(instruction.opcode == Opcode::BrTable);
        CHECK(instruction.branch_targets.size() == 2U);
        CHECK(instruction.branch_targets[0] == 0U);
        CHECK(instruction.branch_targets[1] == 1U);
        CHECK(instruction.default_target == 2U);
    }
    {
        const std::vector<std::uint8_t> bytes = {0x1C, 0x01, 0x7F};
        Reader reader(bytes.data(), bytes.size());
        CHECK(decoder.decode(reader, instruction));
        CHECK(instruction.opcode == Opcode::SelectTyped);
        CHECK(instruction.select_types.size() == 1U);
        CHECK(instruction.select_types.front() == Type::I32);
    }
    {
        const std::vector<std::uint8_t> bytes = {0x28, 0x02, 0x00};
        Reader reader(bytes.data(), bytes.size());
        CHECK(decoder.decode(reader, instruction));
        CHECK(instruction.opcode == Opcode::I32Load);
        CHECK(instruction.memory.alignment_log2 == 2U);
        CHECK(instruction.memory.offset == 0U);
    }
    {
        const std::vector<std::uint8_t> bytes = {0x11, 0x00, 0x00};
        Reader reader(bytes.data(), bytes.size());
        CHECK(decoder.decode(reader, instruction));
        CHECK(instruction.opcode == Opcode::CallIndirect);
        CHECK(instruction.index == 0U);
        CHECK(instruction.table_index == 0U);
    }
    {
        const std::vector<std::uint8_t> unknown = {0xFF};
        Reader reader(unknown.data(), unknown.size());
        CHECK(!decoder.decode(reader, instruction));
        CHECK(reader.error().find("unsupported opcode") != std::string::npos);
    }
}

void testBasicStackRules() {
    const ModuleContext empty_module;
    const FuncType void_signature;
    const FuncType i32_result{{}, {Type::I32}};
    const FuncType i64_result{{}, {Type::I64}};

    CodeBuilder simple;
    simple.op(Opcode::I32Const).s32(42).end();
    expectValid(simple, i32_result, empty_module);

    CodeBuilder mismatch;
    mismatch.op(Opcode::I32Const).s32(1).end();
    expectErrorMessage(mismatch, i64_result, empty_module, "expected i64 but got i32");

    CodeBuilder extra_result;
    extra_result.op(Opcode::I32Const).s32(1)
        .op(Opcode::I32Const).s32(2).end();
    expectErrorMessage(extra_result, i32_result, empty_module,
                       "function result stack does not exactly match");

    CodeBuilder reachable_underflow;
    reachable_underflow.op(Opcode::I32Add).end();
    expectErrorMessage(reachable_underflow, void_signature, empty_module,
                       "stack underflow");

    CodeBuilder truncated_code;
    truncated_code.op(Opcode::I32Const).s32(1);
    ValidationReport report = expectInvalid(truncated_code, i32_result, empty_module);
    CHECK(report.message.find("unexpected end") != std::string::npos);

    CodeBuilder unknown_local;
    unknown_local.localGet(3).end();
    expectErrorMessage(unknown_local, void_signature, empty_module,
                       "unknown local index");
}

void testVariablesGlobalsAndMemory() {
    ModuleContext module = makeControlModule();
    const FuncType mixed_signature{{Type::I32, Type::I64}, {Type::F64}};
    const std::vector<Type> extra_locals = {Type::F32};

    CodeBuilder locals;
    locals.localGet(1)
        .op(Opcode::I64Const).s64(2)
        .op(Opcode::I64Add)
        .op(Opcode::F64ConvertI64S)
        .localGet(2)
        .op(Opcode::Drop)
        .end();
    expectValid(locals, mixed_signature, module, extra_locals);

    const FuncType local_set_signature{{Type::I32}, {Type::I32}};
    CodeBuilder local_set;
    local_set.op(Opcode::I32Const).s32(7).localSet(1).localGet(1).end();
    expectValid(local_set, local_set_signature, module, {Type::I32});

    CodeBuilder local_tee;
    local_tee.op(Opcode::I32Const).s32(7).localTee(1).end();
    expectValid(local_tee, local_set_signature, module, {Type::I32});

    CodeBuilder globals;
    globals.op(Opcode::I32Const).s32(1).globalSet(0)
        .globalGet(1).op(Opcode::Drop).end();
    expectValid(globals, FuncType{}, module);

    CodeBuilder immutable_global;
    immutable_global.op(Opcode::I64Const).s64(1).globalSet(1).end();
    expectErrorMessage(immutable_global, FuncType{}, module, "immutable global");

    CodeBuilder global_type_mismatch;
    global_type_mismatch.op(Opcode::I32Const).s32(1).globalSet(2).end();
    expectErrorMessage(global_type_mismatch, FuncType{}, module,
                       "expected i64 but got i32");

    CodeBuilder memory;
    memory.op(Opcode::I32Const).s32(0)
        .op(Opcode::I32Const).s32(123)
        .memoryOp(Opcode::I32Store, 2, 0)
        .op(Opcode::I32Const).s32(0)
        .memoryOp(Opcode::I32Load, 2, 0)
        .op(Opcode::Drop)
        .end();
    expectValid(memory, FuncType{}, module);

    CodeBuilder unaligned_hint;
    unaligned_hint.op(Opcode::I32Const).s32(0)
        .memoryOp(Opcode::I32Load, 0, 0)
        .op(Opcode::Drop)
        .end();
    expectValid(unaligned_hint, FuncType{}, module);

    CodeBuilder bad_alignment;
    bad_alignment.memoryOp(Opcode::I32Load, 3, 0).end();
    expectErrorMessage(bad_alignment, FuncType{}, module,
                      "natural alignment");

    ModuleContext no_memory;
    CodeBuilder missing_memory;
    missing_memory.op(Opcode::I32Const).s32(0)
        .memoryOp(Opcode::I32Load, 2, 0)
        .op(Opcode::Drop)
        .end();
    expectErrorMessage(missing_memory, FuncType{}, no_memory,
                       "requires a linear memory");

    CHECK(memoryAccessInBounds(0, 4, 65536));
    CHECK(memoryAccessInBounds(65532, 4, 65536));
    CHECK(!memoryAccessInBounds(65533, 4, 65536));
    CHECK(!memoryAccessInBounds(std::numeric_limits<std::uint64_t>::max(), 1, 65536));
    CHECK(naturalMemoryAlignmentLog2(Opcode::I64Load) == 3U);
    CHECK(naturalMemoryAlignmentLog2(Opcode::I32Store8) == 0U);
}

void testCallsAndNumericTypes() {
    ModuleContext module = makeControlModule();
    const FuncType void_signature;
    const FuncType i32_result{{}, {Type::I32}};
    const FuncType f32_result{{}, {Type::F32}};

    CodeBuilder direct_call;
    direct_call.call(0).op(Opcode::Drop).end();
    expectValid(direct_call, void_signature, module);

    CodeBuilder indirect_call;
    indirect_call.op(Opcode::I32Const).s32(5)
        .op(Opcode::I32Const).s32(0)
        .callIndirect(0, 0)
        .end();
    expectValid(indirect_call, i32_result, module);

    CodeBuilder bad_indirect_type;
    bad_indirect_type.op(Opcode::I32Const).s32(0)
        .callIndirect(9, 0).end();
    expectErrorMessage(bad_indirect_type, void_signature, module,
                       "unknown call_indirect type index");

    CodeBuilder table_set;
    table_set.op(Opcode::I32Const).s32(0)
        .localGet(0)
        .op(Opcode::TableSet).u32(0)
        .end();
    expectValid(table_set, FuncType{{Type::FuncRef}, {}}, module);

    CodeBuilder table_get;
    table_get.op(Opcode::I32Const).s32(0)
        .op(Opcode::TableGet).u32(0)
        .end();
    expectValid(table_get, FuncType{{}, {Type::FuncRef}}, module);

    ModuleContext extern_table = makeControlModule();
    extern_table.tables.front().element = Type::ExternRef;
    CodeBuilder extern_table_call;
    extern_table_call.op(Opcode::I32Const).s32(0)
        .op(Opcode::I32Const).s32(0)
        .callIndirect(0, 0).end();
    expectErrorMessage(extern_table_call, i32_result, extern_table,
                       "funcref table");

    CodeBuilder float_arithmetic;
    float_arithmetic.op(Opcode::I32Const).s32(1)
        .op(Opcode::F32ConvertI32S)
        .op(Opcode::F32Const)
        .bytes({0x00, 0x00, 0x80, 0x3F})
        .op(Opcode::F32Add)
        .end();
    expectValid(float_arithmetic, f32_result, ModuleContext{});

    CodeBuilder sign_extension;
    sign_extension.op(Opcode::I32Const).s32(255)
        .op(Opcode::I32Extend8S).end();
    expectValid(sign_extension, i32_result, ModuleContext{});

    CodeBuilder numeric_type_error;
    numeric_type_error.op(Opcode::I64Const).s64(1)
        .op(Opcode::I32Add).end();
    expectErrorMessage(numeric_type_error, void_signature, ModuleContext{},
                       "expected i32 but got i64");
}

void testMultiValueControl() {
    ModuleContext module = makeControlModule();
    const FuncType i32_result{{}, {Type::I32}};
    const FuncType f32_result{{}, {Type::F32}};
    const FuncType if_signature{{Type::I32}, {Type::I32}};

    CodeBuilder block_parameter;
    block_parameter.op(Opcode::I32Const).s32(42)
        .blockType(0)
        .op(Opcode::I32Const).s32(1)
        .op(Opcode::I32Add)
        .end()
        .end();
    expectValid(block_parameter, i32_result, module);

    CodeBuilder outer_value_after_block;
    outer_value_after_block.op(Opcode::I32Const).s32(42)
        .blockValue(Type::I32)
        .op(Opcode::I32Const).s32(1)
        .end()
        .op(Opcode::I32Add)
        .end();
    expectValid(outer_value_after_block, i32_result, ModuleContext{});

    CodeBuilder inner_cannot_pop_outer;
    inner_cannot_pop_outer.op(Opcode::I32Const).s32(42)
        .blockValue(Type::I32)
        .op(Opcode::I32Const).s32(1)
        .op(Opcode::I32Add)
        .end()
        .end();
    expectErrorMessage(inner_cannot_pop_outer, i32_result, ModuleContext{},
                       "stack underflow");

    CodeBuilder nested_multi_value_blocks;
    nested_multi_value_blocks.op(Opcode::I32Const).s32(42)
        .blockType(0)
        .op(Opcode::I32Const).s32(10)
        .blockType(0)
        .op(Opcode::I32Const).s32(1)
        .op(Opcode::I32Add)
        .end()
        .op(Opcode::I32Add)
        .end()
        .end();
    expectValid(nested_multi_value_blocks, i32_result, module);

    CodeBuilder loop_parameter_differs_from_result;
    loop_parameter_differs_from_result.op(Opcode::I32Const).s32(1)
        .op(Opcode::I64Const).s64(2)
        .loopType(1)
        .br(0)
        .end()
        .end();
    expectValid(loop_parameter_differs_from_result, f32_result, module);

    CodeBuilder polymorphic_nested_loop;
    polymorphic_nested_loop.op(Opcode::Unreachable)
        .loopType(1)
        .br(0)
        .end()
        .end();
    expectValid(polymorphic_nested_loop, f32_result, module);

    CodeBuilder loop_parameter_type_mismatch;
    loop_parameter_type_mismatch.op(Opcode::I64Const).s64(1)
        .op(Opcode::I64Const).s64(2)
        .loopType(1)
        .br(0)
        .end()
        .end();
    expectErrorMessage(loop_parameter_type_mismatch, f32_result, module,
                       "expected i32 but got i64");

    CodeBuilder if_else_multi_value;
    if_else_multi_value.localGet(0)
        .op(Opcode::I32Const).s32(0)
        .ifType(0)
        .op(Opcode::Drop)
        .op(Opcode::I32Const).s32(1)
        .elseOp()
        .op(Opcode::Drop)
        .op(Opcode::I32Const).s32(2)
        .end()
        .end();
    expectValid(if_else_multi_value, if_signature, module);

    CodeBuilder if_without_else_same_signature;
    if_without_else_same_signature.op(Opcode::I32Const).s32(42)
        .op(Opcode::I32Const).s32(0)
        .ifType(0)
        .end()
        .end();
    expectValid(if_without_else_same_signature, if_signature, module);

    CodeBuilder if_without_else_different_signature;
    if_without_else_different_signature.op(Opcode::I32Const).s32(42)
        .op(Opcode::I32Const).s32(0)
        .ifType(2)
        .end()
        .end();
    expectErrorMessage(if_without_else_different_signature,
                       FuncType{{}, {Type::I64}}, module,
                       "if without else requires identical parameter and result types");

    CodeBuilder if_condition_type_error;
    if_condition_type_error.op(Opcode::I64Const).s64(0)
        .ifEmpty()
        .end()
        .end();
    expectErrorMessage(if_condition_type_error, FuncType{}, ModuleContext{},
                       "expected i32 but got i64");

    CodeBuilder bad_label_depth;
    bad_label_depth.blockEmpty().br(3).end().end();
    expectErrorMessage(bad_label_depth, FuncType{}, ModuleContext{},
                       "branch label depth is out of range");
}

void testBrTableBoundaries() {
    const FuncType i32_result{{}, {Type::I32}};

    CodeBuilder consistent_table;
    consistent_table.blockValue(Type::I32)
        .blockValue(Type::I32)
        .blockValue(Type::I32)
        .op(Opcode::I32Const).s32(7)
        .op(Opcode::I32Const).s32(0)
        .brTable({0U, 1U}, 2U)
        .end()
        .end()
        .end()
        .end();
    expectValid(consistent_table, i32_result, ModuleContext{});

    CodeBuilder inconsistent_label_types;
    inconsistent_label_types.blockValue(Type::I32)
        .blockValue(Type::I64)
        .brTable({0U}, 1U)
        .end()
        .end();
    expectErrorMessage(inconsistent_label_types, FuncType{}, ModuleContext{},
                       "br_table targets must share identical label types");

    CodeBuilder br_table_payload_mismatch;
    br_table_payload_mismatch.blockValue(Type::I32)
        .op(Opcode::I64Const).s64(7)
        .op(Opcode::I32Const).s32(0)
        .brTable({0U}, 0U)
        .end()
        .end();
    expectErrorMessage(br_table_payload_mismatch, i32_result, ModuleContext{},
                       "expected i32 but got i64");

    CodeBuilder invalid_default;
    invalid_default.brTable({0U}, 4U);
    expectErrorMessage(invalid_default, FuncType{}, ModuleContext{},
                       "branch label depth is out of range");
}

void testStackPolymorphism() {
    const FuncType void_signature;
    const FuncType i32_result{{}, {Type::I32}};

    CodeBuilder explicit_dead_type_conflict;
    explicit_dead_type_conflict.op(Opcode::Unreachable)
        .op(Opcode::I32Const).s32(0)
        .op(Opcode::I64Add)
        .end();
    ValidationReport conflict =
        expectInvalid(explicit_dead_type_conflict, void_signature, ModuleContext{});
    CHECK(conflict.message.find("expected i64 but got i32") != std::string::npos);
    CHECK(conflict.offset == 3U);

    CodeBuilder direct_dead_polymorphic_add;
    direct_dead_polymorphic_add.op(Opcode::Unreachable)
        .op(Opcode::I32Add)
        .end();
    expectValid(direct_dead_polymorphic_add, i32_result, ModuleContext{});

    CodeBuilder dead_nested_frame_underflow;
    dead_nested_frame_underflow.op(Opcode::Unreachable)
        .blockEmpty()
        .op(Opcode::I32Add)
        .end()
        .end();
    expectErrorMessage(dead_nested_frame_underflow, void_signature, ModuleContext{},
                       "stack underflow");

    CodeBuilder bare_polymorphic_select;
    bare_polymorphic_select.op(Opcode::Unreachable)
        .op(Opcode::Select)
        .end();
    expectValid(bare_polymorphic_select, i32_result, ModuleContext{});

    CodeBuilder bare_typed_select;
    bare_typed_select.op(Opcode::Unreachable)
        .op(Opcode::SelectTyped)
        .u32(1)
        .byte(static_cast<std::uint8_t>(Type::I32))
        .end();
    expectValid(bare_typed_select, i32_result, ModuleContext{});

    CodeBuilder explicit_select_conflict;
    explicit_select_conflict.op(Opcode::Unreachable)
        .op(Opcode::I32Const).s32(1)
        .op(Opcode::I64Const).s64(2)
        .op(Opcode::I32Const).s32(0)
        .op(Opcode::Select)
        .end();
    expectErrorMessage(explicit_select_conflict, i32_result, ModuleContext{},
                       "select operands must have the same type");

    CodeBuilder unreachable_then_return_poly;
    unreachable_then_return_poly.op(Opcode::Unreachable)
        .op(Opcode::Return)
        .end();
    expectValid(unreachable_then_return_poly,
                FuncType{{}, {Type::I64}}, ModuleContext{});

    CodeBuilder return_inside_nested_needs_outer_result;
    return_inside_nested_needs_outer_result.op(Opcode::I32Const).s32(42)
        .blockEmpty()
        .op(Opcode::Return)
        .end()
        .end();
    expectErrorMessage(return_inside_nested_needs_outer_result, i32_result,
                       ModuleContext{}, "stack underflow");
}

void testFunctionBodyLocalParsing() {
    const FuncType signature{{Type::I64}, {Type::I32}};

    std::vector<std::uint8_t> body;
    appendUleb128(body, 1);
    appendUleb128(body, 2);
    body.push_back(static_cast<std::uint8_t>(Type::I32));

    CodeBuilder code;
    code.localGet(0).op(Opcode::Drop)
        .localGet(1)
        .localGet(2)
        .op(Opcode::I32Add)
        .end();
    body.insert(body.end(), code.data().begin(), code.data().end());

    ValidationReport report =
        validateFunctionBody(ByteView(body.data(), body.size()), signature, ModuleContext{});
    CHECK(report.valid);
    if (!report.valid) {
        std::cerr << "function body parsing failed at " << report.offset << ": "
                  << report.message << '\n';
    }

    std::vector<std::uint8_t> bad_local_type = {0x01, 0x01, 0x00};
    ValidationReport bad = validateFunctionBody(
        ByteView(bad_local_type.data(), bad_local_type.size()), signature, ModuleContext{});
    CHECK(!bad.valid);
    CHECK(bad.message.find("invalid WebAssembly value type") != std::string::npos);
}

} // namespace

int main() {
    testLeb128Decoding();
    testInstructionDecoder();
    testBasicStackRules();
    testVariablesGlobalsAndMemory();
    testCallsAndNumericTypes();
    testMultiValueControl();
    testBrTableBoundaries();
    testStackPolymorphism();
    testFunctionBodyLocalParsing();

    std::cout << "wasmval tests: " << g_check_count << " checks, "
              << g_failure_count << " failures\n";
    return g_failure_count == 0 ? 0 : 1;
}
