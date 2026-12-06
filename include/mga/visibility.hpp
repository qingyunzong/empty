#ifndef MGA_VISIBILITY_HPP
#define MGA_VISIBILITY_HPP

#include <cstdint>

namespace mga {

using TransactionId = std::uint64_t;
using RecordId = std::uint64_t;

inline constexpr TransactionId kNoTransaction = 0;

class VisibilityView {
public:
    virtual ~VisibilityView() = default;
    virtual bool canSee(TransactionId creator) const = 0;
};

}

#endif
