#include "hammer2/blockref.hpp"

#include <sstream>

namespace hammer2 {

std::string BlockRef::to_string() const {
    std::ostringstream stream;
    stream << "BlockRef{off=0x" << std::hex << offset
           << ", tid=" << std::dec << mirror_tid
           << ", radix=" << radix
           << ", type=" << static_cast<std::uint32_t>(type)
           << ", sha256=" << to_hex(hash).substr(0, 16) << "...}";
    return stream.str();
}

} // namespace hammer2
