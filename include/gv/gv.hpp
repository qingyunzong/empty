#pragma once

// gvkernel — embedded C++17 GVariant-style serialization and zero-copy
// normal-form validation kernel.  Standard library only.
//
// Wire dialect summary (see README.md for the full specification):
//   * Little-endian scalars; natural alignment 1/2/4/8 with zero padding.
//   * Variable arrays and tuples/dict-entries carry a reverse-ordered,
//     adaptive-width frame offset table at the container tail.
//   * Frame width is the smallest of 1/2/4/8 bytes covering the container's
//     total size thresholds 255 / 65535 / 2^32-1.
//   * Variant v = inner value body + 0x00 + inner type signature.
//   * Strings s/o/g are NUL-terminated; s is strict UTF-8 in normal form.

#include "gv/common.hpp"
#include "gv/type.hpp"
#include "gv/value.hpp"
#include "gv/reader.hpp"
