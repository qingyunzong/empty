// Package tracebatch implements a safe, streaming binary codec for trace span
// batches consumed by observability collectors.
//
// The wire stream is a sequence of batch frames. Each frame starts with a
// 10-byte little-endian header containing the fixed magic "TRB1", protocol
// version 1, zero flags and the span count. Every span has a 56-byte fixed
// header followed by its UTF-8 name and typed attributes. All lengths are
// checked against configurable limits before allocation, and parsing never
// assumes that an io.Reader fills a requested buffer.
//
// Block decoding uses Decode and Encode. Arbitrary byte segmentation is
// supported by NewDecoder, DecodeBatch, StreamSpans and Reencode; the same
// parser produces equivalent values for one block and one-byte-at-a-time
// input. Default validation rejects duplicate span IDs, parent cycles,
// end-before-start timestamps, invalid types/encodings, out-of-range lengths
// and truncated streams.
package tracebatch
