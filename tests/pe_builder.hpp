// Minimal in-memory PE image builder used by tests and the fuzzer. Produces
// well-formed PE32 and PE32+ images so individual fields can be corrupted in
// isolation afterwards.

#ifndef PE_SAFE_TESTS_PE_BUILDER_HPP
#define PE_SAFE_TESTS_PE_BUILDER_HPP

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace pe_test {

using Bytes = std::vector<std::uint8_t>;

inline void put16(Bytes& b, std::size_t off, std::uint16_t v) {
    std::memcpy(b.data() + off, &v, 2);
}
inline void put32(Bytes& b, std::size_t off, std::uint32_t v) {
    std::memcpy(b.data() + off, &v, 4);
}
inline void put64(Bytes& b, std::size_t off, std::uint64_t v) {
    std::memcpy(b.data() + off, &v, 8);
}
inline std::uint32_t get32(const Bytes& b, std::size_t off) {
    std::uint32_t v;
    std::memcpy(&v, b.data() + off, 4);
    return v;
}

inline void append16(Bytes& b, std::uint16_t v) {
    b.resize(b.size() + 2);
    put16(b, b.size() - 2, v);
}
inline void append32(Bytes& b, std::uint32_t v) {
    b.resize(b.size() + 4);
    put32(b, b.size() - 4, v);
}
inline void append64(Bytes& b, std::uint64_t v) {
    b.resize(b.size() + 8);
    put64(b, b.size() - 8, v);
}
inline void append_cstr(Bytes& b, const std::string& s) {
    b.insert(b.end(), s.begin(), s.end());
    b.push_back(0);
}

struct Options {
    bool pe32_plus = false;
    bool with_imports = true;
    bool with_exports = true;
    bool with_relocs = true;
    bool with_certificate = true;
    bool forwarder_cycle = false;
    bool section_overlap = false;
    bool ordinal_import = false;
    bool bad_reloc_block = false;
};

// Builds a complete image. The layout uses one section (.rdata style) that
// carries every directory and a second BSS-like section when requested.
inline Bytes build_pe(const Options& opt) {
    constexpr std::uint32_t file_align = 0x200;
    constexpr std::uint32_t sect_align = 0x1000;
    const std::uint32_t ptr_size = opt.pe32_plus ? 8 : 4;

    const std::size_t fixed_opt_size = opt.pe32_plus ? 112 : 96;
    // SizeOfOptionalHeader includes the fixed fields plus all data dirs.
    const std::size_t opt_header_size = fixed_opt_size + 16 * 8;
    const std::size_t headers_size =
        0x40 + 4 + 20 + opt_header_size + 2 * 40;
    // The section table must fit entirely inside the aligned header region.
    const std::size_t headers_file =
        ((headers_size + file_align - 1) / file_align) * file_align;

    // Section payload assembled first so RVAs can be back-patched.
    Bytes payload;
    const std::uint32_t section_rva = sect_align;
    auto rva_of = [&](std::size_t payload_offset) {
        return section_rva + static_cast<std::uint32_t>(payload_offset);
    };

    std::size_t dll_name_off = 0;
    std::size_t import_name_off = 0;
    std::size_t ilt_off = 0;
    std::size_t iat_off = 0;
    std::size_t import_descriptor_off = 0;
    std::size_t export_dir_off = 0;
    std::size_t export_name_off = 0;
    std::size_t eat_off = 0;
    std::size_t names_table_off = 0;
    std::size_t ordinals_table_off = 0;
    std::size_t reloc_off = 0;

    // ---- Imports ----
    if (opt.with_imports) {
        dll_name_off = payload.size();
        append_cstr(payload, "kernel32.dll");
        import_name_off = payload.size();
        append16(payload, 0);          // hint
        append_cstr(payload, "CreateFileA");

        // ILT and IAT (identical content, NUL terminated)
        ilt_off = payload.size();
        std::uint32_t hint_name_rva = rva_of(import_name_off);
        auto append_thunk = [&](std::uint32_t name_rva) {
            if (opt.ordinal_import) {
                if (opt.pe32_plus)
                    append64(payload, 0x8000000000000000ull | 7u);
                else
                    append32(payload, 0x80000000u | 7u);
            } else if (opt.pe32_plus) {
                append64(payload, name_rva);
            } else {
                append32(payload, name_rva);
            }
        };
        append_thunk(hint_name_rva);
        if (opt.pe32_plus) {
            append64(payload, 0);
        } else {
            append32(payload, 0);
        }
        iat_off = payload.size();
        append_thunk(hint_name_rva);
        if (opt.pe32_plus) {
            append64(payload, 0);
        } else {
            append32(payload, 0);
        }

        import_descriptor_off = payload.size();
        append32(payload, rva_of(ilt_off)); // OriginalFirstThunk
        append32(payload, 0);               // TimeDateStamp
        append32(payload, 0);               // ForwarderChain
        append32(payload, rva_of(dll_name_off)); // Name
        append32(payload, rva_of(iat_off)); // FirstThunk
        for (int i = 0; i < 5; ++i) append32(payload, 0); // terminator
    }

    // ---- Exports ----
    if (opt.with_exports) {
        export_dir_off = payload.size();
        payload.resize(payload.size() + 40); // directory back-patched
        export_name_off = payload.size();
        append_cstr(payload, "testdll.dll");

        std::size_t function_a_off = payload.size();
        append_cstr(payload, "FuncA");
        std::size_t function_b_off = payload.size();
        append_cstr(payload, "FuncB");
        std::size_t fwd_name_off = payload.size();
        append_cstr(payload, "testdll.FuncA"); // intra-module forwarder

        eat_off = payload.size();
        std::uint32_t code_rva = section_rva + 0x20; // inside mapped payload
        if (opt.forwarder_cycle) {
            append32(payload, rva_of(fwd_name_off)); // both forward to each
            append32(payload, rva_of(fwd_name_off));
        } else {
            append32(payload, code_rva);
            append32(payload, rva_of(fwd_name_off)); // FuncB -> FuncA
        }

        names_table_off = payload.size();
        append32(payload, rva_of(function_a_off));
        append32(payload, rva_of(function_b_off));
        ordinals_table_off = payload.size();
        append16(payload, 0);
        append16(payload, 1);
    }

    // ---- Relocations: one block with two entries ----
    if (opt.with_relocs) {
        while (payload.size() % 4 != 0) payload.push_back(0);
        reloc_off = payload.size();
        append32(payload, section_rva);         // page RVA (aligned)
        append32(payload, opt.bad_reloc_block ? 6 : 12); // malformed if < 8
        append16(payload, (3u << 12) | 0x010);  // HIGHLOW
        append16(payload, (10u << 12) | 0x020); // DIR64
    }

    const std::size_t payload_file_size =
        ((payload.size() + file_align - 1) / file_align) * file_align;
    payload.resize(payload_file_size, 0);

    // ---- Assemble headers ----
    Bytes image(headers_file, 0);
    // DOS
    put16(image, 0, 0x5A4D);
    put32(image, 0x3c, 0x40);
    // PE signature
    std::size_t pe = 0x40;
    put32(image, pe, 0x00004550);
    std::size_t coff = pe + 4;
    put16(image, coff + 0, opt.pe32_plus ? 0x8664 : 0x014c);
    put16(image, coff + 2, 2); // two sections
    put32(image, coff + 4, 0x12345678);
    put32(image, coff + 8, 0); // symbol table
    put32(image, coff + 12, 0);
    put16(image, coff + 16, static_cast<std::uint16_t>(opt_header_size));
    put16(image, coff + 18, 0x0002); // EXECUTABLE_IMAGE

    std::size_t opt_off = coff + 20;
    put16(image, opt_off + 0, opt.pe32_plus ? 0x020b : 0x010b);
    image[opt_off + 2] = 14; // linker versions
    image[opt_off + 3] = 0;
    std::size_t align_field = opt.pe32_plus ? 32 : 32;
    put32(image, opt_off + align_field, sect_align);
    put32(image, opt_off + align_field + 4, file_align);
    std::size_t size_image_off = opt_off + (opt.pe32_plus ? 56 : 56);
    std::size_t size_headers_off = size_image_off + 4;
    std::size_t checksum_off = size_headers_off + 4;
    put32(image, size_headers_off,
          static_cast<std::uint32_t>(headers_file));
    put16(image, checksum_off + 4, 3); // subsystem CONSOLE

    std::size_t num_rva_off =
        opt_off + (opt.pe32_plus ? 108 : 92); // field offset within header
    put32(image, num_rva_off, 16);
    // Data directories start after the fixed portion of the optional header;
    // the section table follows all directories (i.e. opt_header_size).
    std::size_t dir_off = opt_off + fixed_opt_size;
    std::size_t sect = opt_off + opt_header_size;
    auto write_section = [&](std::size_t base, const char* name,
                             std::uint32_t vsize, std::uint32_t vrva,
                             std::uint32_t raw_size,
                             std::uint32_t raw_ptr) {
        std::memcpy(image.data() + base, name, std::strlen(name));
        put32(image, base + 8, vsize);
        put32(image, base + 12, vrva);
        put32(image, base + 16, raw_size);
        put32(image, base + 20, raw_ptr);
        put32(image, base + 36, 0x60000020); // CNT_CODE|MEM_EXEC|READ
    };
    write_section(sect, ".rdata",
                  static_cast<std::uint32_t>(payload_file_size), section_rva,
                  static_cast<std::uint32_t>(payload_file_size),
                  static_cast<std::uint32_t>(headers_file));
    // Second section: BSS (no raw data), starts after the payload page.
    std::uint32_t bss_rva = section_rva + sect_align;
    if (opt.section_overlap) {
        bss_rva = section_rva; // overlap -> must be rejected
    }
    write_section(sect + 40, ".bss", sect_align, bss_rva, 0, 0);

    std::uint32_t size_of_image = bss_rva + sect_align;
    put32(image, size_image_off, size_of_image);

    // Entry point inside the mapped section
    put32(image, opt_off + 16, section_rva + 0x10);

    // Data directories
    if (opt.with_imports) {
        put32(image, dir_off + 1 * 8, rva_of(import_descriptor_off));
        put32(image, dir_off + 1 * 8 + 4, 40); // descriptor + zero terminator
    }
    if (opt.with_exports) {
        put32(image, dir_off + 0 * 8, rva_of(export_dir_off));
        put32(image, dir_off + 0 * 8 + 4, 40);
    }
    if (opt.with_relocs) {
        put32(image, dir_off + 5 * 8, rva_of(reloc_off));
        put32(image, dir_off + 5 * 8 + 4, 12);
    }

    // Append payload
    image.insert(image.end(), payload.begin(), payload.end());

    // Back-patch export directory (only valid once payload is appended).
    if (opt.with_exports) {
        std::size_t ed = headers_file + export_dir_off;
        put32(image, ed + 12, rva_of(export_name_off)); // Name
        put32(image, ed + 16, 1);                       // Base
        put32(image, ed + 20, 2);                       // NumberOfFunctions
        put32(image, ed + 24, 2);                       // NumberOfNames
        put32(image, ed + 28, rva_of(eat_off));
        put32(image, ed + 32, rva_of(names_table_off));
        put32(image, ed + 36, rva_of(ordinals_table_off));
    }

    // ---- Authenticode certificate (file offset based, 8-byte aligned) ----
    if (opt.with_certificate) {
        if (image.size() % 8 != 0) image.resize((image.size() + 7) & ~7u, 0);
        std::uint32_t cert_offset =
            static_cast<std::uint32_t>(image.size());
        constexpr std::uint32_t cert_payload = 24;
        constexpr std::uint32_t cert_length =
            8 + cert_payload; // 32, already 8 aligned
        Bytes cert(cert_length, 0);
        put32(cert, 0, cert_length);
        put16(cert, 4, 0x0200); // WIN_CERT_REVISION_2_0
        put16(cert, 6, 2);      // WIN_CERT_TYPE_PKCS_SIGNED_DATA
        image.insert(image.end(), cert.begin(), cert.end());
        put32(image, dir_off + 4 * 8, cert_offset);
        put32(image, dir_off + 4 * 8 + 4, cert_length);
    }

    (void)ptr_size;
    return image;
}

} // namespace pe_test

#endif // PE_SAFE_TESTS_PE_BUILDER_HPP
