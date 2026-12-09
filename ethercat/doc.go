// Package ethercat implements a zero-allocation, panic-safe streaming
// codec and auditor for EtherCAT (IEC 61158 Type 12 / ETG.1000) frames with
// chained datagrams.
//
// The package validates the three failure classes that dominate bypass
// audits of industrial motion-control masters:
//
//   - Outer 11-bit frame length must close exactly against the sum of the
//     nested datagram encodings (10-byte header + data + 2-byte WKC each).
//   - The M (More) flag in byte 7 (1-based) of every datagram header must
//     match the physical payload boundary: a set M on the final datagram and
//     a cleared M with trailing bytes are both rejected.
//   - Logical/physical/distributed-clock addressing fields are bounds-checked
//     against their address spaces so that no decoded length can drive an
//     out-of-bounds read.
//
// All decode entry points operate on bounded-length wire fields and never
// index without an explicit length check, so malformed or malicious input
// produces errors instead of panics. The package holds no mutable global
// state; DecodeFrame is safe for concurrent use on distinct destination
// slices, and each StreamDecoder is intended for a single goroutine.
package ethercat
