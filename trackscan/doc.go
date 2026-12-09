// Package trackscan implements a defensive, stateful parser for externally
// submitted multi-track binary event streams used by digital synthesis
// scheduling backends.
//
// The parser is built around three hard guarantees:
//
//   - No input, however malformed, can cause an out-of-range slice panic.
//     Every read goes through a bounded Guard that knows the physical length
//     of the current track.
//   - Input may arrive in arbitrarily sized fragments. The Scanner retains
//     only the bytes needed to finish the current delta-time or event and
//     resumes transparently when more data is fed.
//   - Every anomaly is reported as a structured Violation carrying the
//     track identifier, absolute track-relative offset, offending byte and
//     boundary arithmetic (declared size versus bytes physically available),
//     after which the scanner realigns to the next plausible event boundary
//     and continues.
//
// # Wire format
//
// A stream is a container followed by track chunks:
//
//	magic        4 bytes  "DSTS"
//	version      uint16   big-endian, currently 1
//	trackCount   uint16   big-endian
//	track chunk:
//	  trackID    uint32   big-endian
//	  length     uint32   big-endian, physical payload length in bytes
//	  payload    length bytes
//
// A track payload is a sequence of events:
//
//	delta-time   variable-length quantity (VLQ), 1 to 4 bytes
//	event        one of:
//	  channel message  status 0x80..0xEF followed by a fixed number of
//	                   data bytes (2 for 0x8/0x9/0xA/0xB/0xE, 1 for 0xC/0xD);
//	                   when the next byte is a data byte (high bit clear) and
//	                   a channel status has previously been established, the
//	                   running status is reused implicitly
//	  extended sysex   0xF0 or 0xF7, then VLQ payload length, then payload
//	  meta event       0xFF, meta-type byte, VLQ length, then payload;
//	                   0xFF 0x2F 0x00 marks the end of the track
//
// VLQ bytes carry seven payload bits each; every byte except the last has
// its high bit set. A VLQ must not exceed four bytes. Sysex/meta events
// whose declared payload crosses the physical track end, running status
// used before any status was established and over-long VLQs are all
// reported as violations rather than triggering panics.
package trackscan
