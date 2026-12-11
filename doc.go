// Package cyphal implements Cyphal/CAN transport framing, transfer
// fragmentation, and bounded streaming reassembly.
//
// # Frame model
//
// A Frame carries a 29-bit extended CAN ID and a data field whose final byte
// is the Cyphal tail byte. The tail byte contains start-of-transfer (SOT),
// end-of-transfer (EOT), toggle, and 5-bit transfer-ID fields.
//
// # Reassembly guarantees
//
// Reassembler validates the tail-byte state machine, keeps transfer-ID
// sequence spaces isolated, rejects non-final frames that are not fully
// utilized, and verifies the CRC-16/CCITT-FALSE over multi-frame payloads.
// Contexts are bounded: all payload storage is allocated by New and never
// grows. If every context is busy, the least-recently-used one is evicted.
//
// A Reassembler is safe for concurrent use. Push returns an owned payload
// copy; PushFunc is the zero-copy, zero-allocation hot path.
//
// # Byte streams
//
// AppendFrame and StreamDecoder use a deterministic byte-stream format:
//
//	little-endian uint32 CAN ID | one DLC byte | DLC data bytes
//
// StreamDecoder retains at most one frame of state, so whole, randomly
// fragmented, and one-byte feeds produce identical frame sequences.
package cyphal
