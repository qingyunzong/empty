// Package sflow is a dependency-free implementation of the sFlow
// version 5 datagram protocol (the sFlow.org specification evolved
// from RFC 3176) over XDR (RFC 4506): big-endian, 4-byte aligned.
//
// # Codec
//
// MarshalDatagram and ParseDatagram implement the full wire codec for
// IPv4 and IPv6 agent addresses, standard and expanded flow samples,
// standard and expanded counter samples, raw packet headers, extended
// switch/router records and the generic interface and Ethernet counter
// groups.
//
// Enterprise/format discriminators travel as one packed 32-bit word:
// a 20-bit enterprise number in the high bits and a 12-bit format
// number in the low bits. Use PackEnterpriseFormat and
// UnpackEnterpriseFormat to manipulate them.
//
// Records whose enterprise is unknown to this package are retained as
// RawRecord (or RawSample at the sample level) after bounds checking,
// so parsing continues with every later record instead of aborting.
//
// # Malformed datagram defense
//
// Every nested sample and record is read through a sub-reader bounded
// to exactly its declared length. A declared length that escapes its
// container or the UDP payload produces ErrTruncated; a length that is
// not 4-byte aligned, an unsupported version/address family, or any
// unconsumed trailing bytes produce ErrMalformed. XDR opaque padding
// tails are validated as well.
//
// # Sequence loss and rate estimation
//
// SequenceDetector tracks sequence numbers per
// (AgentIP, SubAgentID, DataSource, kind) key and reports gaps,
// duplicates, reordering and exact 32-bit wraps.
//
// RateEstimator expands 1-in-N flow samples without bias using the
// sample_pool delta multiplied by the sampling rate, and derives
// interface rates from modular 64-bit octet and 32-bit packet counter
// deltas so a counter wrap is measured exactly rather than as a
// negative value.
package sflow
