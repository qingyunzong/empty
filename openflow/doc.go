// Package openflow is a zero-dependency streaming codec for OpenFlow 1.3.x
// control-plane traffic, built for passive TCP-bypass security auditing.
//
// # Threat model
//
// The decoder is hardened against the malformed-traffic classes seen on
// audited switch/controller links:
//
//   - 8-byte headers whose total length is below HeaderLen are rejected
//     fatally before any body access, so framing can never read past a frame.
//   - OXM match TLVs are bounds-checked before indexing: forged length fields,
//     mask flags on non-maskable fields, wrong canonical lengths and unknown
//     standard fields are all reported without ever dereferencing past the
//     match area. 8-byte alignment padding must be zero.
//   - Multipart exchanges are keyed by (message type, xid, multipart selector);
//     any cross-transaction or out-of-order fragment aborts and discards the
//     open exchange. Per-exchange fragment and byte caps and a hard 8 MiB
//     ceiling guarantee bounded memory even when a terminator never arrives.
//
// Any TCP segmentation produces identical decoded output: Reader accumulates
// bytes itself and only emits whole, validated frames.
//
// One Reader/Writers models one TCP direction; use one pair per direction.
// Values of distinct Readers are independent and may be used concurrently.
package openflow
