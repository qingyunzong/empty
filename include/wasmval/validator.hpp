#pragma once

#include "wasmval/opcode.hpp"
#include "wasmval/types.hpp"

#include <cstdint>
#include <vector>

namespace wasmval {

ValidationReport validateInstructions(
    ByteView code,
    const FuncType& signature,
    const std::vector<Type>& declaredLocals,
    const ModuleContext& module);

ValidationReport validateFunctionBody(
    ByteView body,
    const FuncType& signature,
    const ModuleContext& module);

bool memoryAccessInBounds(std::uint64_t address,
                          std::uint32_t accessSize,
                          std::uint64_t memoryBytes);

std::uint32_t naturalMemoryAlignmentLog2(Opcode opcode);

} // namespace wasmval
