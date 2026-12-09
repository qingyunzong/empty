// Package drda provides a safe, streaming verifier and byte-exact codec for
// DRDA DSS frames carrying embedded DDM objects.
//
// The wire layout implemented here is the six-byte DSSHDR:
//
//	LL      uint16 big-endian, total DSS length including DSSHDR
//	Magic   byte   0xD0
//	DSSFMT  byte   flags 0x80/0x40/0x20/0x10 plus low four-bit DSS type
//	RC      uint16 big-endian request correlation identifier
//
// Each DSS payload is a sequence of DDM objects. The ordinary object prefix
// is LL(uint16, including LL and CP) followed by CP(uint16). The package also
// accepts its explicit extended form: marker 0xFFFF, a uint32 total length,
// then CP. Every length is checked against the enclosing DSS boundary before
// slicing or allocation.
//
// Use NewDecoder for an io.Reader such as net.Conn, or NewStreamParser for
// push-style TCP chunks. ParseStream and VerifyBytes provide one-shot
// verification. Parsed frames retain their exact Raw bytes, so
// Frame.MarshalBinary is byte-for-byte round-trip stable.
package drda
