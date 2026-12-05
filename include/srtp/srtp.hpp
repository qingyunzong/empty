#pragma once

// SRTP (RFC 3711) embeddable C++17 toolkit:
//   - RFC 3711 Section 4.3.1/4.3.3 AES-CM key derivation (labels 0x00-0x05,
//     112-bit master salt, 48-bit index, key derivation rate rotation)
//   - RFC 3711 Appendix A 48-bit packet index estimation
//   - sliding 64/128-bit replay bitmap
//   - built-in AES-128-CTR and HMAC-SHA1 (zero third-party dependencies)
//   - multi-MKI key ring with smooth rekey rotation
//   - SRTP and SRTCP (31-bit index + E bit) protect/unprotect pipeline

#include "srtp/aes128.hpp"
#include "srtp/bytes.hpp"
#include "srtp/gateway.hpp"
#include "srtp/hmac_sha1.hpp"
#include "srtp/index_estimate.hpp"
#include "srtp/key_ring.hpp"
#include "srtp/kdf.hpp"
#include "srtp/replay_window.hpp"
#include "srtp/sha1.hpp"
