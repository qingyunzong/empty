// Package spicestream implements bounded, fragment-tolerant streaming codecs for
// SPICE SpiceDataHeader (18-byte packed full header) and SpiceMiniDataHeader
// (6-byte packed compact header) virtual-channel frames.
//
// The package is intended for a TCP transport security proxy. A Reader is tied
// to one ordered byte stream and one negotiated header format/channel context.
// Every declared body length is checked against the 16 MiB hard limit before a
// buffer is allocated. SpiceSubMessageList offsets are resolved relative to the
// end of the data header and are fully bounds-checked; aliased or overlapping
// offsets are rejected.
//
// A Reader is safe for concurrent ReadFrame calls because calls are serialized,
// but a single SPICE channel normally has one reader goroutine. Separate Reader
// instances and all package-level codec functions are safe for concurrent use.
package spicestream
