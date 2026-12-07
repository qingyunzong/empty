#!/usr/bin/env python3
"""Development-only cross-check oracle for gvkernel.

Uses ctypes against the system GLib GVariant serializer to print canonical
little-endian bytes for scalar / fixed-layout values.  The gvkernel test suite
embeds the same vectors as golden expectations (tests/test_codec.cpp).

Not part of the C++ build or tests; only needs libglib-2.0 on Linux.

Usage: python3 tools/glib_oracle.py
"""

import ctypes
import ctypes.util


def configure(glib):
    prototypes = {
        "g_variant_type_string_is_valid": (ctypes.c_int, [ctypes.c_char_p]),
        "g_variant_new_boolean": (ctypes.c_void_p, [ctypes.c_int]),
        "g_variant_new_byte": (ctypes.c_void_p, [ctypes.c_uint8]),
        "g_variant_new_int16": (ctypes.c_void_p, [ctypes.c_int16]),
        "g_variant_new_uint16": (ctypes.c_void_p, [ctypes.c_uint16]),
        "g_variant_new_int32": (ctypes.c_void_p, [ctypes.c_int32]),
        "g_variant_new_uint32": (ctypes.c_void_p, [ctypes.c_uint32]),
        "g_variant_new_int64": (ctypes.c_void_p, [ctypes.c_int64]),
        "g_variant_new_uint64": (ctypes.c_void_p, [ctypes.c_uint64]),
        "g_variant_new_double": (ctypes.c_void_p, [ctypes.c_double]),
        "g_variant_new_string": (ctypes.c_void_p, [ctypes.c_char_p]),
        "g_variant_new_variant": (ctypes.c_void_p, [ctypes.c_void_p]),
        "g_variant_ref_sink": (ctypes.c_void_p, [ctypes.c_void_p]),
        "g_variant_get_size": (ctypes.c_size_t, [ctypes.c_void_p]),
        "g_variant_get_data": (ctypes.c_void_p, [ctypes.c_void_p]),
        "g_variant_new_tuple": (
            ctypes.c_void_p,
            [ctypes.POINTER(ctypes.c_void_p), ctypes.c_size_t],
        ),
    }
    for name, (restype, argtypes) in prototypes.items():
        func = getattr(glib, name)
        func.restype = restype
        func.argtypes = argtypes


def variant_bytes(glib, value):
    glib.g_variant_ref_sink(value)
    size = glib.g_variant_get_size(value)
    ptr = glib.g_variant_get_data(value)
    return ctypes.string_at(ptr, size) if ptr and size else b""


def main():
    glib = ctypes.CDLL(ctypes.util.find_library("glib-2.0"))
    configure(glib)

    for sig in ["b", "y", "n", "q", "i", "u", "x", "t", "d", "s", "o",
                "g", "v", "mi", "ms", "as", "ai", "(is)", "(si)", "{sv}",
                "a{sv}", "()"]:
        valid = bool(glib.g_variant_type_string_is_valid(sig.encode()))
        print(f"sig {sig!r:10} valid={valid}")

    cases = [
        ("b=1", glib.g_variant_new_boolean(1)),
        ("y=0xab", glib.g_variant_new_byte(0xAB)),
        ("n=-2", glib.g_variant_new_int16(-2)),
        ("q=0x1234", glib.g_variant_new_uint16(0x1234)),
        ("i=0x11223344", glib.g_variant_new_int32(0x11223344)),
        ("u=0x55667788", glib.g_variant_new_uint32(0x55667788)),
        ("x=-1", glib.g_variant_new_int64(-1)),
        ("t=0x99AABBCCDDEEFF00",
         glib.g_variant_new_uint64(0x99AABBCCDDEEFF00)),
        ("d=1.0", glib.g_variant_new_double(1.0)),
        ("d=-2.5", glib.g_variant_new_double(-2.5)),
        ("s='hi'", glib.g_variant_new_string(b"hi")),
        ("o='/org/foo/Bar'",
         glib.g_variant_new_string(b"/org/foo/Bar")),
        ("g='(si)'", glib.g_variant_new_string(b"(si)")),
        ("v<-s 'x'",
         glib.g_variant_new_variant(glib.g_variant_new_string(b"x"))),
    ]
    glib.g_variant_new_maybe.restype = ctypes.c_void_p
    glib.g_variant_new_maybe.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    type_new = glib.g_variant_type_new
    type_new.restype = ctypes.c_void_p
    type_new.argtypes = [ctypes.c_char_p]
    mi_type = type_new(b"i")
    cases.append(("m i some(7)",
                  glib.g_variant_new_maybe(mi_type,
                                           glib.g_variant_new_int32(7))))
    cases.append(("m i none",
                  glib.g_variant_new_maybe(mi_type, None)))

    for name, value in cases:
        data = variant_bytes(glib, value)
        print(f"bytes {name:24} len={len(data):2} hex={data.hex(' ')}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
