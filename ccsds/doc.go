// Package ccsds provides streaming encoding, decoding and bounded
// reassembly for CCSDS 133.0-B Space Packets.
//
// A wire packet starts with a six-octet primary header. The Packet Data
// Length field stores the number of Packet Data Field octets minus one, so
// the complete packet is between 7 and 65542 octets.
//
// Decoder reads from an io.Reader and therefore behaves identically for a
// complete buffer, fixed-size chunks, or one byte at a time. Reassembler
// maintains independent sequence-state machines for interleaved APIDs and
// enforces explicit memory limits instead of accumulating unbounded
// segmented transfers.
//
// Decoder, Encoder and Reassembler instances are not safe for concurrent
// use on the same instance. Run one instance per goroutine/stream; package
// functions and configuration defaults contain no mutable global state.
package ccsds
