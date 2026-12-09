#include <scsiparse/scsiparse.hpp>

#include <array>
#include <cstdio>
#include <span>

int main() {
    // Variable-length WRITE(32): opcode 0x7F, Additional CDB Length = 24.
    std::array<std::byte, 32> cdb{};
    cdb[0] = std::byte{0x7F};
    cdb[7] = std::byte{24};
    if (auto [view, result] =
            scsiparse::parse_cdb(std::span<const std::byte>{cdb});
        result.ok()) {
        std::printf("CDB group %u, validated %zu bytes\n",
                    view.group_code(), view.size());
    }

    // Descriptor-format sense frame with one TLV descriptor.
    std::array<std::byte, 16> sense{};
    sense[0] = std::byte{0x72}; // descriptor format, current error
    sense[7] = std::byte{8};    // ADDITIONAL SENSE LENGTH
    sense[8] = std::byte{0x01}; // descriptor type
    sense[9] = std::byte{0x06}; // descriptor length
    auto [sview, sresult] =
        scsiparse::parse_sense(std::span<const std::byte>{sense});
    if (sresult.ok()) {
        std::printf("Sense descriptors validated: %zu\n",
                    sview.descriptor_count());
    }
}
