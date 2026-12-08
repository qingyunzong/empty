// Package fix44 provides incremental reassembly and strict encoding/decoding
// for FIX 4.4 messages carried over a delimited byte stream.
//
// The framing parser uses tag 9 (BodyLength) to locate the exact end of the
// body. In particular, tag 96 (RawData) is consumed by the length declared in
// tag 95 (RawDataLength), so 0x01 bytes inside binary data never terminate a
// field or a message. The checksum in tag 10 is verified over every byte
// before the checksum field.
//
// StreamDecoder accepts arbitrary byte slices, including one byte at a time,
// and produces the same messages as feeding the complete stream at once.
//
// The exported codec functions are safe for concurrent use. A single
// StreamDecoder is also safe for concurrent Feed/Write and Next calls because
// its internal buffer and state are guarded by a mutex; concurrent writers
// are serialized, so their relative byte order is determined by call order.
package fix44
