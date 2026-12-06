#include "wasmval/reader.hpp"
#include "wasmval/types.hpp"
#include "wasmval/validator.hpp"

#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

bool readName(wasmval::Reader& reader, std::string& name) {
    std::uint32_t length = 0;
    if (!reader.readU32Leb128(length)) {
        return false;
    }
    wasmval::ByteView bytes;
    if (!reader.readBytes(length, bytes)) {
        return false;
    }
    name.assign(reinterpret_cast<const char*>(bytes.data), bytes.size);
    return true;
}

bool readLimits(wasmval::Reader& reader,
                std::uint64_t& minimum,
                std::uint64_t& maximum,
                bool& has_maximum) {
    std::uint8_t flags = 0;
    std::uint32_t minimum32 = 0;
    if (!reader.readByte(flags) || !reader.readU32Leb128(minimum32)) {
        return false;
    }
    if (flags > 1U) {
        reader.fail("unsupported limits flags");
        return false;
    }

    minimum = minimum32;
    has_maximum = (flags & 0x01U) != 0;
    maximum = 0;
    if (has_maximum) {
        std::uint32_t maximum32 = 0;
        if (!reader.readU32Leb128(maximum32)) {
            return false;
        }
        maximum = maximum32;
    }
    return true;
}

bool parseTypeSection(wasmval::Reader& reader, wasmval::ModuleContext& module) {
    std::uint32_t count = 0;
    if (!reader.readU32Leb128(count)) {
        return false;
    }

    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint8_t form = 0;
        if (!reader.readByte(form) || form != 0x60U) {
            reader.fail("expected a function type (0x60)");
            return false;
        }

        wasmval::FuncType type;
        std::uint32_t parameter_count = 0;
        std::uint32_t result_count = 0;
        if (!reader.readU32Leb128(parameter_count)) {
            return false;
        }
        for (std::uint32_t j = 0; j < parameter_count; ++j) {
            wasmval::Type value = wasmval::Type::Unknown;
            if (!wasmval::readValueType(reader, value)) {
                return false;
            }
            type.params.push_back(value);
        }

        if (!reader.readU32Leb128(result_count)) {
            return false;
        }
        for (std::uint32_t j = 0; j < result_count; ++j) {
            wasmval::Type value = wasmval::Type::Unknown;
            if (!wasmval::readValueType(reader, value)) {
                return false;
            }
            type.results.push_back(value);
        }
        module.types.push_back(std::move(type));
    }
    return true;
}

bool parseImportSection(wasmval::Reader& reader, wasmval::ModuleContext& module) {
    std::uint32_t count = 0;
    if (!reader.readU32Leb128(count)) {
        return false;
    }

    for (std::uint32_t i = 0; i < count; ++i) {
        std::string module_name;
        std::string field_name;
        std::uint8_t kind = 0;
        if (!readName(reader, module_name) || !readName(reader, field_name) ||
            !reader.readByte(kind)) {
            return false;
        }

        switch (kind) {
        case 0x00: {
            std::uint32_t type_index = 0;
            if (!reader.readU32Leb128(type_index)) {
                return false;
            }
            if (type_index >= module.types.size()) {
                reader.fail("imported function has unknown type index");
                return false;
            }
            module.functions.push_back(module.types[type_index]);
            break;
        }
        case 0x01: {
            wasmval::TableType table;
            if (!wasmval::readValueType(reader, table.element)) {
                return false;
            }
            if (!readLimits(reader, table.minimumElements, table.maximumElements,
                            table.hasMaximum)) {
                return false;
            }
            module.tables.push_back(table);
            break;
        }
        case 0x02: {
            wasmval::MemoryType memory;
            if (!readLimits(reader, memory.minimumPages, memory.maximumPages,
                            memory.hasMaximum)) {
                return false;
            }
            module.memories.push_back(memory);
            break;
        }
        case 0x03: {
            wasmval::GlobalType global;
            std::uint8_t mutability = 0;
            if (!wasmval::readValueType(reader, global.type) ||
                !reader.readByte(mutability)) {
                return false;
            }
            if (mutability > 1U) {
                reader.fail("invalid global mutability");
                return false;
            }
            global.isMutable = (mutability == 1U);
            module.globals.push_back(global);
            break;
        }
        default:
            reader.fail("unsupported import kind");
            return false;
        }
    }
    return true;
}

bool parseFunctionSection(wasmval::Reader& reader,
                         wasmval::ModuleContext& module,
                         std::vector<std::uint32_t>& defined_type_indices) {
    std::uint32_t count = 0;
    if (!reader.readU32Leb128(count)) {
        return false;
    }

    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t type_index = 0;
        if (!reader.readU32Leb128(type_index)) {
            return false;
        }
        if (type_index >= module.types.size()) {
            reader.fail("defined function has unknown type index");
            return false;
        }
        defined_type_indices.push_back(type_index);
        module.functions.push_back(module.types[type_index]);
    }
    return true;
}

bool parseTableSection(wasmval::Reader& reader, wasmval::ModuleContext& module) {
    std::uint32_t count = 0;
    if (!reader.readU32Leb128(count)) {
        return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        wasmval::TableType table;
        if (!wasmval::readValueType(reader, table.element) ||
            !readLimits(reader, table.minimumElements, table.maximumElements,
                         table.hasMaximum)) {
            return false;
        }
        module.tables.push_back(table);
    }
    return true;
}

bool parseMemorySection(wasmval::Reader& reader, wasmval::ModuleContext& module) {
    std::uint32_t count = 0;
    if (!reader.readU32Leb128(count)) {
        return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        wasmval::MemoryType memory;
        if (!readLimits(reader, memory.minimumPages, memory.maximumPages,
                        memory.hasMaximum)) {
            return false;
        }
        module.memories.push_back(memory);
    }
    return true;
}

bool parseGlobalSection(wasmval::Reader& reader, wasmval::ModuleContext& module) {
    std::uint32_t count = 0;
    if (!reader.readU32Leb128(count)) {
        return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        wasmval::GlobalType global;
        std::uint8_t mutability = 0;
        if (!wasmval::readValueType(reader, global.type) ||
            !reader.readByte(mutability)) {
            return false;
        }
        if (mutability > 1U) {
            reader.fail("invalid global mutability");
            return false;
        }
        global.isMutable = (mutability == 1U);
        module.globals.push_back(global);
    }
    return true;
}

bool validateCodeSection(wasmval::Reader& reader,
                          const wasmval::ModuleContext& module,
                          const std::vector<std::uint32_t>& defined_type_indices,
                          std::string& error_message,
                          std::size_t& error_offset,
                          std::uint32_t& function_count) {
    if (!reader.readU32Leb128(function_count)) {
        return false;
    }
    if (function_count != defined_type_indices.size()) {
        error_message = "code section function count does not match function section";
        error_offset = reader.position();
        return false;
    }

    for (std::uint32_t i = 0; i < function_count; ++i) {
        std::uint32_t body_size = 0;
        wasmval::ByteView body;
        if (!reader.readU32Leb128(body_size) || !reader.readBytes(body_size, body)) {
            return false;
        }

        const std::uint32_t type_index = defined_type_indices[i];
        const wasmval::ValidationReport report =
            wasmval::validateFunctionBody(body, module.types[type_index], module);
        if (!report.valid) {
            error_message = "function " + std::to_string(i) + ": " + report.message;
            error_offset = report.offset;
            return false;
        }
    }
    return true;
}

std::vector<std::uint8_t> readFile(const char* path, bool& ok) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        ok = false;
        return {};
    }
    input.seekg(0, std::ios::end);
    const std::streamoff length = input.tellg();
    if (length < 0) {
        ok = false;
        return {};
    }
    input.seekg(0, std::ios::beg);

    std::vector<std::uint8_t> data(static_cast<std::size_t>(length));
    if (length > 0 &&
        !input.read(reinterpret_cast<char*>(data.data()), length)) {
        ok = false;
        return {};
    }
    ok = true;
    return data;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: wasmval <module.wasm>\n";
        return 2;
    }

    bool file_ok = false;
    const std::vector<std::uint8_t> data = readFile(argv[1], file_ok);
    if (!file_ok) {
        std::cerr << "cannot read " << argv[1] << '\n';
        return 2;
    }

    wasmval::Reader reader(data.data(), data.size());
    std::uint32_t magic = 0;
    std::uint32_t version = 0;
    if (!reader.readFixedU32(magic) || !reader.readFixedU32(version)) {
        std::cerr << "malformed WebAssembly header\n";
        return 1;
    }
    if (magic != 0x6D736100U || version != 1U) {
        std::cerr << "not a supported WebAssembly 1.0 module\n";
        return 1;
    }

    wasmval::ModuleContext module;
    std::vector<std::uint32_t> defined_type_indices;
    std::uint32_t validated_functions = 0;

    while (reader.ok() && reader.remaining() > 0) {
        std::uint8_t section_id = 0;
        std::uint32_t section_size = 0;
        wasmval::ByteView payload;
        if (!reader.readByte(section_id) || !reader.readU32Leb128(section_size) ||
            !reader.readBytes(section_size, payload)) {
            std::cerr << "malformed module section header: " << reader.error() << '\n';
            return 1;
        }

        wasmval::Reader section(payload);
        bool parsed = true;
        switch (section_id) {
        case 1: parsed = parseTypeSection(section, module); break;
        case 2: parsed = parseImportSection(section, module); break;
        case 3: parsed = parseFunctionSection(section, module, defined_type_indices); break;
        case 4: parsed = parseTableSection(section, module); break;
        case 5: parsed = parseMemorySection(section, module); break;
        case 6: parsed = parseGlobalSection(section, module); break;
        case 10: {
            std::string error_message;
            std::size_t error_offset = 0;
            parsed = validateCodeSection(section, module, defined_type_indices,
                                         error_message, error_offset,
                                         validated_functions);
            if (!parsed) {
                std::cerr << argv[1] << ": code validation failed at body offset "
                          << error_offset << ": " << error_message << '\n';
                return 1;
            }
            break;
        }
        default:
            break;
        }

        if (!parsed || !section.ok()) {
            std::cerr << argv[1] << ": section " << static_cast<unsigned>(section_id)
                      << " parse/validation error at offset " << section.errorOffset()
                      << ": " << section.error() << '\n';
            return 1;
        }
    }

    if (!reader.ok()) {
        std::cerr << argv[1] << ": " << reader.error() << '\n';
        return 1;
    }

    std::cout << argv[1] << ": valid (" << validated_functions
              << " function bodies)\n";
    return 0;
}
