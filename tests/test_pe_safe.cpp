#include "pe_safe/pe_safe.hpp"
#include "pe_builder.hpp"

#include <cstdio>
#include <cstdlib>
#include <span>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            ++g_failures;                                                    \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,    \
                         #cond);                                             \
        }                                                                    \
    } while (0)

std::span<const std::byte> as_span(const pe_test::Bytes& bytes) {
    return {reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()};
}

pe_safe::ParseError parse(const pe_test::Bytes& bytes,
                          std::unique_ptr<pe_safe::PeImage>& image) {
    return pe_safe::parse(as_span(bytes), image);
}

void test_valid_images() {
    for (bool plus : {false, true}) {
        pe_test::Options opt;
        opt.pe32_plus = plus;
        pe_test::Bytes bytes = pe_test::build_pe(opt);
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(bytes, image) == pe_safe::ParseError::kOk);
        CHECK(image != nullptr);
        CHECK(image->is_pe32_plus() == plus);
        CHECK(image->section_count() == 2);
        CHECK(image->sections().size() == 2);
        CHECK(image->sections()[0].name == ".rdata");
        CHECK(image->sections()[1].name == ".bss");
        CHECK(image->sections()[1].pointer_to_raw_data == 0);
        CHECK(image->machine() ==
              (plus ? pe_safe::Machine::kAmd64 : pe_safe::Machine::kI386));

        // Imports
        CHECK(image->imports().size() == 1);
        const auto& dll = image->imports()[0];
        CHECK(dll.name == "kernel32.dll");
        CHECK(dll.functions.size() == 1);
        CHECK(!dll.functions[0].by_ordinal);
        CHECK(dll.functions[0].name == "CreateFileA");

        // Exports
        CHECK(image->export_dll_name() == "testdll.dll");
        CHECK(image->exports().size() == 2);
        CHECK(image->exports()[0].name == "FuncA");
        CHECK(image->exports()[0].ordinal == 1);
        CHECK(image->exports()[0].rva != 0);
        CHECK(!image->exports()[0].forwarded);
        CHECK(image->exports()[1].name == "FuncB");
        CHECK(image->exports()[1].forwarded);
        CHECK(image->exports()[1].forwarder == "testdll.FuncA");

        // Relocations
        CHECK(image->relocations().size() == 1);
        const auto& block = image->relocations()[0];
        CHECK(block.page_rva == 0x1000);
        CHECK(block.entries.size() == 4);
        std::uint16_t first_entry;
        std::memcpy(&first_entry, block.entries.data(), 2);
        CHECK(pe_safe::PeImage::reloc_type(first_entry) == 3);

        // Certificates
        CHECK(image->certificates().size() == 1);
        const auto& cert = image->certificates()[0];
        CHECK(cert.length == 32);
        CHECK(cert.certificate_type == 2);
        CHECK(cert.data.size() == 24);

        // Authenticode hash parts cover the whole file minus exclusions.
        const auto& auth = image->authenticode();
        CHECK(!auth.checksum_field.empty());
        CHECK(!auth.security_entry.empty());
        CHECK(!auth.certificate_table.empty());
        std::size_t hashed = 0;
        for (auto part : auth.hash_parts) hashed += part.size();
        CHECK(hashed == bytes.size() - 4 - 8 - 32);

        // RVA translation: header identity mapping and section mapping.
        CHECK(image->rva_to_offset(0) == 0);
        CHECK(image->rva_to_offset(0x1000) == image->size_of_headers());
        CHECK(image->rva_to_offset(0xfffffff0) == pe_safe::PeImage::npos);

        // Zero-copy: view addresses point into the original buffer.
        CHECK(reinterpret_cast<const std::uint8_t*>(dll.name.data()) >=
                  bytes.data() &&
              reinterpret_cast<const std::uint8_t*>(dll.name.data()) <
                  bytes.data() + bytes.size());
    }
}

void test_dos_and_offsets() {
    pe_test::Options opt;
    pe_test::Bytes good = pe_test::build_pe(opt);

    {
        pe_test::Bytes b = good;
        pe_test::put16(b, 0, 0x0000);
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) == pe_safe::ParseError::kBadDosSignature);
    }
    {
        pe_test::Bytes b = good;
        pe_test::put32(b, 0x3c, 16); // points back into DOS header
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) == pe_safe::ParseError::kPeOffsetOverlap);
    }
    {
        pe_test::Bytes b = good;
        pe_test::put32(b, 0x3c, 0x7fffffff); // past EOF
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) == pe_safe::ParseError::kBadPeOffset);
    }
    {
        pe_test::Bytes b = good;
        pe_test::put32(b, 0x40, 0x44444444); // bad PE signature
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) == pe_safe::ParseError::kBadPeSignature);
    }
    {
        pe_test::Bytes b = good;
        b.resize(32); // truncated before DOS header end
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) == pe_safe::ParseError::kTruncated);
    }
    {
        pe_test::Bytes b = good;
        b.resize(b.size() - 40); // cut into certificate / file tail
        std::unique_ptr<pe_safe::PeImage> image;
        pe_safe::ParseError error = parse(b, image);
        CHECK(error != pe_safe::ParseError::kOk);
    }
}

void test_section_and_rva_attacks() {
    {
        pe_test::Options opt;
        opt.section_overlap = true;
        pe_test::Bytes b = pe_test::build_pe(opt);
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) == pe_safe::ParseError::kSectionOverlap);
    }
    {
        pe_test::Bytes b = pe_test::build_pe(pe_test::Options{});
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) == pe_safe::ParseError::kOk);
        // RVA inside the BSS-only section has no file backing.
        std::span<const std::byte> view;
        CHECK(!image->rva_bytes(0x2500, 4, view));
        CHECK(image->rva_to_offset(0x2500) == pe_safe::PeImage::npos);
        // Range straddling the end of the mapped region is rejected.
        CHECK(!image->rva_bytes(0x1fff, 8, view));
    }
    {
        pe_test::Bytes b = pe_test::build_pe(pe_test::Options{});
        // Corrupt SizeOfRawData to extend the section beyond EOF.
        std::size_t coff = 0x44;
        std::size_t opt_h = coff + 20;
        std::size_t dir = opt_h + 96;
        std::size_t sect = dir + 128;
        pe_test::put32(b, sect + 16, 0x7fffffff);
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) == pe_safe::ParseError::kBadSection);
    }
}

void test_directory_attacks() {
    pe_test::Bytes good = pe_test::build_pe(pe_test::Options{});
    {
        // Import directory RVA pointing into an unmapped hole.
        pe_test::Bytes b = good;
        std::size_t dir = 0x44 + 20 + 96;
        pe_test::put32(b, dir + 1 * 8, 0x3000);
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) == pe_safe::ParseError::kDirectoryUnmapped);
    }
    {
        // Certificate table extending past end of file.
        pe_test::Bytes b = good;
        std::size_t dir = 0x44 + 20 + 96;
        pe_test::put32(b, dir + 4 * 8 + 4, 0x7fffffff);
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) == pe_safe::ParseError::kCertificateOverflow);
    }
    {
        // Certificate start not 8-byte aligned.
        pe_test::Bytes b = good;
        std::size_t dir = 0x44 + 20 + 96;
        pe_test::put32(b, dir + 4 * 8, 123);
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) ==
              pe_safe::ParseError::kCertificateMisaligned);
    }
    {
        // Forwarder cycle must be rejected.
        pe_test::Options opt;
        opt.forwarder_cycle = true;
        pe_test::Bytes b = pe_test::build_pe(opt);
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(b, image) == pe_safe::ParseError::kForwarderCycle);
    }
}

void test_truncated_import_name() {
    pe_test::Bytes b = pe_test::build_pe(pe_test::Options{});
    std::size_t dir = 0x44 + 20 + 96; // fixed optional header ends here
    constexpr std::uint32_t kSectionRva = 0x1000;
    constexpr std::size_t kHeadersFile = 0x200;
    auto to_file = [](std::uint32_t rva) {
        return static_cast<std::size_t>(rva - kSectionRva) + kHeadersFile;
    };
    std::uint32_t import_rva = pe_test::get32(b, dir + 8);
    std::size_t import_file = to_file(import_rva);
    std::uint32_t ilt_rva = pe_test::get32(b, import_file);
    std::size_t ilt_file = to_file(ilt_rva);

    // Place the hint/name at the final bytes of the mapped payload page so
    // no NUL terminator can exist inside the mapped region.
    std::uint32_t target_rva = 0x1000 + 0x200 - 2;
    std::size_t target_file = to_file(target_rva);
    for (std::size_t i = 0; i < 2; ++i) b[target_file + i] = 'A';
    pe_test::put32(b, ilt_file, target_rva);

    std::unique_ptr<pe_safe::PeImage> image;
    pe_safe::ParseError error = parse(b, image);
    CHECK(error == pe_safe::ParseError::kImportNameTruncated ||
          error == pe_safe::ParseError::kImportTruncated ||
          error == pe_safe::ParseError::kUnmappedRva);

    // A name-table RVA pointing into an unmapped hole is also rejected.
    pe_test::Bytes b2 = pe_test::build_pe(pe_test::Options{});
    std::uint32_t import_rva2 = pe_test::get32(b2, dir + 8);
    std::size_t import_file2 = to_file(import_rva2);
    std::uint32_t ilt_rva2 = pe_test::get32(b2, import_file2);
    pe_test::put32(b2, to_file(ilt_rva2), 0x3000);
    std::unique_ptr<pe_safe::PeImage> image2;
    CHECK(parse(b2, image2) != pe_safe::ParseError::kOk);
}

void test_empty_and_corner_inputs() {
    std::unique_ptr<pe_safe::PeImage> image;
    CHECK(pe_safe::parse(nullptr, 0, image) ==
          pe_safe::ParseError::kTruncated);
    pe_test::Bytes empty;
    CHECK(parse(empty, image) == pe_safe::ParseError::kTruncated);
    pe_test::Bytes mz_only(64, 0);
    pe_test::put16(mz_only, 0, 0x5a4d);
    pe_test::put32(mz_only, 0x3c, 64);
    CHECK(parse(mz_only, image) == pe_safe::ParseError::kBadPeOffset);
}

void test_ordinal_import_and_bad_reloc() {
    for (bool plus : {false, true}) {
        pe_test::Options opt;
        opt.pe32_plus = plus;
        opt.ordinal_import = true;
        pe_test::Bytes bytes = pe_test::build_pe(opt);
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(bytes, image) == pe_safe::ParseError::kOk);
        CHECK(image->imports().size() == 1);
        const auto& fn = image->imports()[0].functions;
        CHECK(fn.size() == 1);
        CHECK(fn[0].by_ordinal);
        CHECK(fn[0].ordinal == 7);
        CHECK(fn[0].name.empty());
    }

    {
        pe_test::Options opt;
        opt.bad_reloc_block = true;
        pe_test::Bytes bytes = pe_test::build_pe(opt);
        std::unique_ptr<pe_safe::PeImage> image;
        CHECK(parse(bytes, image) == pe_safe::ParseError::kRelocTruncated);
    }
}

void test_no_optional_directories() {
    // Image with every data directory empty: still parses headers/sections.
    pe_test::Bytes bytes = pe_test::build_pe(pe_test::Options{});
    std::size_t dir = 0x44 + 20 + 96;
    for (int i = 0; i < 16; ++i) {
        pe_test::put32(bytes, dir + i * 8, 0);
        pe_test::put32(bytes, dir + i * 8 + 4, 0);
    }
    std::unique_ptr<pe_safe::PeImage> image;
    CHECK(parse(bytes, image) == pe_safe::ParseError::kOk);
    CHECK(image->imports().empty());
    CHECK(image->exports().empty());
    CHECK(image->relocations().empty());
    CHECK(image->certificates().empty());
    // Authenticode still exposes the checksum field and full-image hashing.
    std::size_t hashed = 0;
    for (auto part : image->authenticode().hash_parts) hashed += part.size();
    // Checksum (4) and the security data-directory entry (8) are always
    // excluded; with an empty security dir there is no certificate table.
    CHECK(hashed == bytes.size() - 4 - 8);
}

} // namespace

int main() {
    test_valid_images();
    test_dos_and_offsets();
    test_section_and_rva_attacks();
    test_directory_attacks();
    test_truncated_import_name();
    test_empty_and_corner_inputs();
    test_ordinal_import_and_bad_reloc();
    test_no_optional_directories();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
