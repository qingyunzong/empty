// SPDX-License-Identifier: MIT
#include "skmap/policy.hpp"

#include "skmap/sock_map.hpp"
#include "skmap/socket.hpp"

namespace skmap {

Verdict msg_redirect_map(SkMsg& msg, SockMap& map, std::size_t key,
                         std::uint32_t flags) {
    (void)msg;
    std::shared_ptr<SkSocket> target = map.get(key);
    if (target == nullptr) {
        return Verdict::lookup_miss();
    }
    return Verdict::redirect(target->id(), flags);
}

Verdict msg_redirect_hash(SkMsg& msg, SockHash& map, const Tuple4& key,
                          std::uint32_t flags) {
    (void)msg;
    std::shared_ptr<SkSocket> target = map.lookup(key);
    if (target == nullptr) {
        return Verdict::lookup_miss();
    }
    return Verdict::redirect(target->id(), flags);
}

} // namespace skmap
