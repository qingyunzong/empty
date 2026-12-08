// Package ospfv3 implements strict, allocation-conscious encoding and
// decoding for OSPFv3 (RFC 5340) packets and Link State Advertisements.
//
// Supported packet bodies are Hello, Database Description, Link State
// Request, Link State Update and Link State Acknowledgment. Supported LSA
// bodies include Router, Network, Inter-Area Router, Inter-Area Prefix,
// AS-External, NSSA-External, Link-Local and Intra-Area Prefix. Group
// Membership and unassigned LSA function codes are preserved byte-for-byte
// as UnknownLSA values instead of being interpreted.
//
// Every complete LSA is checked for:
//
//   - a length of at least 20 bytes and an exact match to the supplied data;
//   - an LS age whose low 15 bits do not exceed MaxAge (the DoNotAge bit is
//     decoded separately);
//   - a valid Fletcher-16 checksum over the LSA excluding the LS age;
//   - body-specific structure, including exact router link and network
//     neighbor counts;
//   - prefix lengths no greater than 128 and exact 32-bit alignment,
//     zero padding and zero unused address bits.
//
// Every complete packet is checked for a version-3 header, a known packet
// type, an exact Packet Length match (including rejection of trailing
// authentication-like bytes), a valid Internet checksum, and a body whose
// size exactly accounts for the declared packet length.
//
// DecodeLSA and DecodePacket fully validate their input. ValidateLSA and
// ValidatePacket provide validating fast paths. The zero-allocation paths
// make the package suitable for high-rate bypass collection. Decoder and
// Encoder reuse result and output buffers; they are per-goroutine objects.
//
// Unknown LSAs are copied into UnknownLSA so that callers can pass them
// through after the input buffer has been recycled. Known LSA body slices
// alias the input buffer and must not outlive it.
package ospfv3
