// Package mcodec is an incremental streaming codec for the Memcached binary
// protocol and the Meta Text protocol.
//
// A Decoder accepts arbitrarily fragmented TCP byte streams through repeated
// Feed calls and reconstructs complete protocol frames through Next. The wire
// protocol of a connection is auto-detected from the first byte:
//   - 0x80/0x81 marks a Memcached binary frame (request/response);
//   - any other printable byte starts a Meta Text command/response line.
//
// The detection is sticky for the lifetime of a Decoder until Reset is called,
// matching the Memcached convention that one TCP connection speaks one wire
// protocol.
//
// All frame payloads are returned as zero-copy slices of the decoder's internal
// buffer; they stay valid until the next Feed or Next call. Use Frame.Clone
// when a frame must outlive the decoder buffer.
//
// Security properties:
//   - every frame is bounded by Config.MaxFrameSize, checked as soon as the
//     frame header is available, before any payload allocation;
//   - buffer growth is driven exclusively by bytes actually fed by the
//     caller, never by attacker-declared body/value lengths, so a frame that
//     claims a 100 MiB value cannot trigger a giant allocation;
//   - binary headers with key_length+extras_length > total_body_length are
//     rejected instead of causing integer underflow;
//   - Meta lines reject illegal whitespace, empty tokens, unknown/duplicate
//     flag tokens and malformed flag values.
package mcodec
