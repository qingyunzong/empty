// Package msrp implements a dependency-free streaming RFC 4975 MSRP codec.
//
// Decoder.Feed accepts any TCP segmentation, including one-byte writes. Frame
// bodies are consumed according to Byte-Range rather than by scanning for the
// seven-hyphen end sentinel, so a sentinel embedded in message content cannot
// terminate a frame early. The end line is checked only after the declared
// number of body bytes has been consumed.
//
// Session reassembles ordered chunks, rejects gaps, overlaps, wildcard ranges
// and transaction-id mismatches, and enforces a default 16 MiB session limit.
package msrp
