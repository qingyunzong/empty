// Package boltcodec provides a dependency-free streaming codec for SOFABolt
// v1 and v2 RPC frames.
//
// Decoder accepts arbitrary byte fragments from a TCP stream. Partial frames
// remain buffered until a complete frame is available. Decoded frame payloads
// are copied before internal buffer compaction, so a returned Frame remains
// valid until the caller releases it.
//
// The codec validates fixed-header layout, class-name/header/content length
// arithmetic, maximum frame size, and the optional SOFABolt v2 CRC32 trailer.
// The default frame limit is one MiB; NewDecoder and NewFrameEncoder accept a
// hard maximum of four MiB so buffered frame bytes and payload copies stay
// below the package's 16 MiB working-memory bound.
// A malformed frame makes the Decoder terminal; the connection should be
// reset because the byte stream can no longer be safely resynchronized.
package boltcodec
