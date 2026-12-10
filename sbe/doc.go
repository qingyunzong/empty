// Package sbe provides a zero-external-dependency, schema-driven streaming
// codec and strict verifier for FIX Simple Binary Encoding style messages.
//
// The package models the standard 8-byte little-endian SBE message header,
// uint16 root/group block lengths, unsigned repeating-group dimensions
// (uint8/uint16/uint32 counts), nested groups, and length-prefixed variable
// data. Schema.Compile derives compact fixed-block contracts and rejects
// overlapping layouts or uint16 block overflow.
//
// Security boundaries:
//
//   - Walk and Schema.Split prove every header, block, dimension product,
//     nested entry, and variable-data endpoint against the supplied bytes.
//   - All count and offset arithmetic is checked before slicing. Wire counts
//     are unsigned; signed offsets from untrusted input are never used.
//   - Schema.Split partitions concatenated frames without ambiguity and its
//     returned frame slices reconstruct the input exactly.
//   - StreamDecoder verifies io.Reader streams with reused bounded block
//     buffers and drains variable data through a small scratch buffer.
//   - MarketSchema/DecodeMarketInto is the allocation-free reference hot path
//     used by benchmarks and concurrency tests.
//
// The package imports only the Go standard library.
package sbe
