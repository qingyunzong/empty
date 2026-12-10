// Package ptpv2 implements a bounded, allocation-conscious codec for the
// PTPv2 wire format defined by IEEE 1588-2008 and IEEE 1588-2019.
//
// The package supports Sync, Follow_Up, Delay_Req, Delay_Resp and Announce
// messages together with their trailing TLV chains. Decoding is strictly
// bounds-checked: short headers, conflicting message lengths, short fixed
// bodies, out-of-bounds or odd-length TLVs, and truncated streams return
// *ParseError values instead of panicking.
//
// For concatenated byte streams, use StreamDecoder.Feed with arbitrary chunk
// boundaries and call Finish at end-of-stream. The same logical stream
// produces the same ordered messages and absolute ParseError.Offset whether
// it is supplied as one block, random chunks, or one byte at a time. Create
// one StreamDecoder per clock domain/session; DecodeMessage is stateless and
// safe for concurrent use.
package ptpv2
