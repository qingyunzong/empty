// Package chblock implements bounded streaming codec and validation for the
// ClickHouse Native and RowBinary column-block subsets used by the gateway.
//
// The decoder reads through a small reusable buffer and never requires the
// complete block in memory. The same parser is therefore equivalent when the
// source is a normal io.Reader, a OneByteReader, or a ChunkReader with tiny
// chunks. Every count declared by the wire is checked against Config limits
// before the corresponding slice is allocated, and decoded model memory is
// charged to one per-block Budget.
//
// The package validates the block payload formats rather than TCP packet
// framing or compressed Data packets. Gateways should first remove packet
// headers and decompress payloads, then feed the resulting block stream to
// DecodeNative, DecodeNativeTCP, DecodeRowBinary, or a BlockStream.
//
// Unsupported or malformed input returns *ProtocolError with a stable Code.
// The package creates no goroutines and has no mutable global state, so
// independent decoders are safe to run concurrently.
package chblock
