// SPDX-License-Identifier: MIT
//
// SK_MSG verdict state machine types and map-redirect helper equivalents.
#pragma once

#include "skmap/types.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>

namespace skmap {

class SkMsg;
class SkSocket;
class SockMap;
class SockHash;

// Result of a SK_MSG裁决 program. `action` is one of SK_PASS/SK_DROP/
// SK_REDIRECT; for SK_REDIRECT `target_socket` is the resolved virtual socket
// id and `flags` carries BPF_F_INGRESS.
struct Verdict {
    int action = SK_PASS;
    std::uint64_t target_socket = 0;
    std::uint32_t flags = 0;
    // Set by map/hash redirect helpers when the lookup missed; used for
    // diagnostics only.
    bool lookup_failed = false;

    static Verdict pass() noexcept { return Verdict{SK_PASS, 0, 0}; }
    static Verdict drop() noexcept { return Verdict{SK_DROP, 0, 0}; }
    static Verdict redirect(std::uint64_t target_socket, std::uint32_t flags = 0) noexcept {
        return Verdict{SK_REDIRECT, target_socket, flags};
    }
    static Verdict redirect_ingress(std::uint64_t target_socket) noexcept {
        return Verdict{SK_REDIRECT, target_socket, BPF_F_INGRESS};
    }
    static Verdict lookup_miss() noexcept {
        return Verdict{SK_DROP, 0, 0, true};
    }

    bool is_redirect() const noexcept { return action == SK_REDIRECT; }
};

// Context handed to a policy callback. The policy may mutate `msg`
// (pull/push/pop, apply/cork requests) and inspect `socket`; it must not call
// back into the engine (the engine lock is held while the policy runs).
struct VerdictContext {
    SkMsg& msg;
    SkSocket& socket;
};

using PolicyFn = std::function<Verdict(VerdictContext&)>;

// `bpf_msg_redirect_map`: resolve fixed-array slot `key` and return a
// SK_REDIRECT verdict. An empty/missing slot yields SK_DROP.
Verdict msg_redirect_map(SkMsg& msg, SockMap& map, std::size_t key,
                         std::uint32_t flags = 0);

// `bpf_msg_redirect_hash`: resolve a four-tuple key in a sockhash.
Verdict msg_redirect_hash(SkMsg& msg, SockHash& map, const Tuple4& key,
                          std::uint32_t flags = 0);

} // namespace skmap
