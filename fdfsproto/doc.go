// Package fdfsproto implements streaming, allocation-bounded encoding and
// decoding of the FastDFS wire protocol for bypass/sidecar gateways.
//
// Wire format handled by this package:
//
//	+----------------------------+---------+------------+
//	| pkg_len (8B, big endian)   | cmd (1B)| status (1B)|  fixed 10-byte header
//	+----------------------------+---------+------------+
//	| body (pkg_len bytes)                            |
//	+-------------------------------------------------+
//
// Bodies may embed a fixed 16-byte, NUL-padded group name field and a
// MetaData key/value stream of the form key 0x01 value 0x02 ...
//
// Security invariants enforced on decode:
//
//   - pkg_len is rejected when negative (high bit set) or larger than
//     MaxPkgLen (16 MiB), before any allocation proportional to it.
//   - pkg_len is rejected when smaller than the fixed path header required
//     by the command (see MinBodyLen), so truncated fixed fields can never
//     be sliced out of bounds.
//   - A Decoder never buffers more than HeaderSize+MaxPkgLen bytes for a
//     single frame, regardless of what the peer claims or dribbles.
//   - Group name fields must be exactly NUL-padded: garbage after the
//     terminator, a missing terminator in a short field, empty names and
//     characters outside [A-Za-z0-9._-] are all rejected.
//   - MetaData streams are strictly parsed: every record must be
//     key 0x01 value 0x02, keys must be non-empty, and neither key nor
//     value may contain a raw separator byte, so delimiter tampering and
//     truncation are detected instead of silently misrouted.
//
// Fragmentation equivalence: Decoder.Feed accepts arbitrary byte slices.
// The sequence of frames delivered to the FrameHandler depends only on the
// byte stream, never on how the stream was split across Feed calls.
//
// Concurrency: the package keeps no mutable global state. A Decoder or
// MetaDataBuilder is not safe for concurrent use; give each connection its
// own instance and no synchronization is required.
//
// Throughput: when a full frame is already present in the caller's slice,
// it is dispatched to the handler with zero copies and zero allocations;
// buffering only happens for genuinely partial frames.
package fdfsproto
