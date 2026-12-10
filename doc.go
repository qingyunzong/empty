// Package framecodec parses and builds RFC 2427/2684 Frame Relay
// encapsulated frames and ATM AAL5 CPCS-PDUs for packet probes.
//
// Decoders are stateless and safe for concurrent use. They never slice a
// payload until all address, control, SNAP, AAL5 trailer, and size bounds have
// been checked. Returned byte slices alias the caller's input; copy them if the
// input storage will be reused.
//
// StreamDecoder adds explicit packet-boundary accumulation. A Frame Relay byte
// stream has no self-describing end marker, so the caller must invoke
// FinishFrameRelay or FinishAAL5 at each captured-packet boundary. Any split of
// those bytes across Write calls produces the same decoded packet as a single
// call.
package framecodec

// MaxPacketSize is the maximum accepted size of one complete encapsulated
// packet, including all headers, payload, padding, and trailers.
const MaxPacketSize = 8 << 20
