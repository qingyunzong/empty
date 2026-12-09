// Package pcep implements strict, allocation-conscious decoding and encoding
// for the PCEP binary wire protocol defined by RFC 5440.
//
// The package validates the four-byte common message header, the four-byte
// common object headers, four-byte Object-Length alignment, the RP and LSPA
// fixed bodies and TLV boundaries, and every variable-length ERO subobject
// stride against the enclosing object and message lengths.
//
// All parsing functions are safe for concurrent use on independent byte
// slices. StreamDecoder and Reader model one TCP connection and are not
// intended to be shared between goroutines. Malformed or fragmented input
// always returns an error rather than panicking.
package pcep
