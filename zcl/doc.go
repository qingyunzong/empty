// Package zcl implements a bounds-checked, streaming Zigbee Cluster Library
// (ZCL) codec for gateway-side passive decoding.
//
// The package covers three tightly validated units:
//
//   - ZCL frame headers, including the manufacturer-specific bit that switches
//     the header between a 3-byte and a 5-byte layout.
//   - Discrete attribute report arrays, where every attribute value is decoded
//     through a strict data-type registry so that a declared type length can
//     never run past the remaining bytes.
//   - OTA upgrade image sub-element (sub-tag) streams, with overflow-safe
//     offset arithmetic that rejects wrap-around and truncated records.
//
// All decoders are pure functions over a byte slice and report
// ErrTruncated for an incomplete prefix instead of a partial result or a
// panic. Feeding a frame one byte at a time therefore produces exactly the
// same units as feeding the whole buffer at once; see Assembler.
package zcl
