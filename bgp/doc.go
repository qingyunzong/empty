// Package bgp implements a dependency-free, streaming BGP-4 wire codec.
//
// It supports RFC 4271 OPEN/UPDATE/NOTIFICATION/KEEPALIVE messages,
// RFC 4760 MP_REACH_NLRI and MP_UNREACH_NLRI attributes, RFC 5492
// capabilities, and RFC 6793 four-octet AS numbers.  Malformed UPDATE
// input is returned as a *BGPError whose Action follows the RFC 7606
// split between treat-as-withdraw, attribute discard, AFI/SAFI disable,
// and session reset.
//
// Decoding is zero-copy with respect to the supplied wire buffer: returned
// slices reference that buffer.  StreamDecoder can obtain frame buffers
// from a BufferPool; call Message.Release after the decoded message is no
// longer needed when the message owns a pooled buffer.
package bgp
