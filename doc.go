// Package openvpnframe implements a strict, allocation-conscious codec and
// validator for the cleartext header of OpenVPN control/ACK frames that a
// boundary encryption-tunnel bypass detector inspects.
//
// Wire layout (all multi-byte integers are big-endian) for every
// control-class opcode (P_CONTROL_*, P_ACK_V1, P_HARD_RESET_*, P_EXIT_V1):
//
//	Offset    Size      Field
//	0         1         First byte: opcode = b[0]>>3 (5 bits), key id = b[0]&0x07 (3 bits)
//	1         8         Local (sender) session ID, 64 random bits
//	9         4         Outer Packet-ID / message sequence, uint32 (replay anchor)
//	13        1         ACK count N (the ACK "length" byte)
//	14        4*N       ACK Packet-ID array, uint32 per entry
//	14 + 4*N  8         Remote (peer) session ID the ACK array belongs to
//	22 + 4*N  variable  Control-message payload, optionally followed by a fixed
//	                    length HMAC authentication tail (16/20/32 bytes)
//
// The parser never trusts the declared ACK count: it proves that
// 14 + 4*N + 8 bytes are present before touching the array or the remote
// session ID, so an oversized ACK count can never cause an out-of-bounds
// read. A non-zero (indeed any) ACK array requires the trailing 8-byte remote
// session ID to be present; a zero-valued remote session is legal for an
// initial client hard reset and is not rejected. A reserved HMAC tail whose
// declared length is not fully present is a hard truncation error and the
// replay window is never advanced for such a frame.
//
// Concurrency model: ParseHeader, Decode and EncodeControl are pure
// functions over their arguments and are safe to call from many goroutines
// simultaneously. ReplayWindow and ReplayRegistry synchronize their mutable
// bitmap state and are also safe for concurrent use.
//
// Performance: ParseHeader returns a Header by value and aliases the ACK
// array through a sub-slice of the input, so the hot decode path performs
// zero heap allocations. The package benchmark target is at least
// 1,500,000 decoded frames per second on a single core.
package openvpnframe
