#pragma once

#include <cstddef>
#include <cstdint>
#include <array>
#include <string>
#include <vector>

namespace wasmval {

enum class Type : std::uint8_t {
    Unknown = 0,
    I32 = 0x7F,
    I64 = 0x7E,
    F32 = 0x7D,
    F64 = 0x7C,
    FuncRef = 0x70,
    ExternRef = 0x6F,
};

constexpr bool isNumericType(Type type) noexcept {
    return type == Type::I32 || type == Type::I64 ||
           type == Type::F32 || type == Type::F64;
}

constexpr bool isReferenceType(Type type) noexcept {
    return type == Type::FuncRef || type == Type::ExternRef;
}

constexpr const char* typeName(Type type) noexcept {
    switch (type) {
    case Type::Unknown: return "unknown";
    case Type::I32: return "i32";
    case Type::I64: return "i64";
    case Type::F32: return "f32";
    case Type::F64: return "f64";
    case Type::FuncRef: return "funcref";
    case Type::ExternRef: return "externref";
    }
    return "invalid";
}

struct ByteView {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;

    ByteView() = default;
    ByteView(const std::uint8_t* data_, std::size_t size_)
        : data(data_), size(size_) {}

    template <std::size_t N>
    ByteView(const std::array<std::uint8_t, N>& bytes)
        : data(bytes.data()), size(N) {}
};

struct FuncType {
    std::vector<Type> params;
    std::vector<Type> results;
};

struct LocalDecl {
    std::uint32_t count = 0;
    Type type = Type::I32;
};

struct GlobalType {
    Type type = Type::I32;
    bool isMutable = false;
};

struct MemoryType {
    std::uint64_t minimumPages = 0;
    bool hasMaximum = false;
    std::uint64_t maximumPages = 0;
};

struct TableType {
    Type element = Type::FuncRef;
    std::uint64_t minimumElements = 0;
    bool hasMaximum = false;
    std::uint64_t maximumElements = 0;
};

struct ModuleContext {
    std::vector<FuncType> types;
    std::vector<FuncType> functions;
    std::vector<GlobalType> globals;
    std::vector<MemoryType> memories;
    std::vector<TableType> tables;
};

struct ValidationReport {
    bool valid = false;
    std::size_t offset = 0;
    std::string message;

    explicit operator bool() const noexcept { return valid; }
};

} // namespace wasmval
