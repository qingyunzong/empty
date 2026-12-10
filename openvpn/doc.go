// Package openvpn provides a dependency-free streaming codec and concurrent
// replay checker for the TCP-framed OpenVPN wire layouts used by a bypass
// audit gateway.
//
// Every TCP record starts with a big-endian uint16 inner-frame length. The
// first inner byte stores the opcode in its high five bits and key_id in its
// low three bits. Control and ACK frames contain an eight-byte session ID, a
// uint8 packet_id_array_len, that many uint32 ACK packet IDs, and an
// eight-byte remote session ID only when the ACK array is non-empty. Control
// frames then contain their uint32 control packet ID followed by payload.
// P_DATA_V2 adds a three-byte peer ID after the first byte; P_DATA_V1 does
// not.
//
// Decoder reads arbitrary io.Reader chunk boundaries, StreamParser feeds TCP
// chunks directly, and ReplayChecker maintains bounded per-session 64-bit
// sliding windows. A Decoder or StreamParser instance is intended for one
// TCP stream at a time; ReplayChecker is safe for concurrent use.
package openvpn
