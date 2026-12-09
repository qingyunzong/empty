// Package rmcp implements a strict, streaming codec and validator for the
// RMCP / RMCP+ wire format used by IPMI v2.0 out-of-band management
// (UDP port 623).
//
// The package decodes one RMCP datagram at a time and enforces every
// structural invariant defined by the DMTF ASF 2.0 RMCP header and the
// IPMI Second Generation v2.0 specification (section 13):
//
//   - RMCP version byte must be 0x06 and the RMCP reserved byte must be 0x00;
//   - the Message Class byte is decoded as ACK bit (0x80), reserved bits
//     (0x60) and the 5-bit class code (6 = ASF, 7 = IPMI/RMCP+, 8 = OEM);
//   - class 0x06 (ASF) and class 0x07 (RMCP+) are dispatched to their own
//     parsers, so the shared value 0x06 (RMCP version == ASF class) can never
//     make an ASF ping/pong be misparsed as a Session 2.0 message;
//   - the RMCP+ Session Header (AuthType/Format, Payload Type with the
//     0x80 encryption and 0x40 authentication flag bits, Session ID, Session
//     Sequence Number and 16-bit Payload Length) is fully bounds checked;
//   - the Integrity Pad Length / Integrity Pad / Next Header / Integrity Data
//     trailer is closed against the declared Payload Length, including the
//     4-byte alignment rule and the 0xFF integrity pad fill;
//   - confidentiality (AES-CBC-128) region alignment and post-decryption
//     Confidentiality Pad Length limits are checked through helpers;
//   - every slice operation is guarded, so malformed or adversarial input
//     returns a *ValidationError instead of panicking.
//
// Parse and all other package-level functions are stateless and safe for
// concurrent use by multiple goroutines. A StreamDecoder frames messages from
// an io.Reader for stream-oriented transports; for the native UDP transport a
// service reads a datagram and calls ParseDatagram.
//
// Basic usage:
//
//	pkt, err := rmcp.ParseDatagram(udpPayload,
//	    rmcp.WithIntegrityTagLength(12),
//	    rmcp.WithConfidentialityBlockSize(16))
//	if err != nil {
//	    // reject / log rmcp.CodeOf(err)
//	}
//	if pkt.IsRMCPPlus() && pkt.Security != nil {
//	    covered := pkt.IntegrityCovered() // AuthType byte .. Next Header
//	    // verify pkt.Security.IntegrityData with the session integrity key
//	}
//
// Outbound framing is built with Builder:
//
//	raw, err := (&rmcp.Builder{
//	    Sequence:      0xFF,
//	    PayloadType:   rmcp.PayloadIPMI,
//	    Authenticated: true,
//	    Encrypted:     true,
//	    SessionID:     sessionID,
//	    SequenceNumber: seq,
//	    Body:          ciphertext,
//	    Signer:        signHMAC, // called over the integrity-covered bytes
//	}).Build(rmcp.WithIntegrityTagLength(12),
//	    rmcp.WithConfidentialityBlockSize(16))
//
// The package intentionally does not implement RAKP, AES or HMAC itself: the
// service supplies negotiated algorithms through Signer and the session
// profile options, while this package owns wire framing and closure.
package rmcp
