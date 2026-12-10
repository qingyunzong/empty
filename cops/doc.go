// Package cops implements an incremental RFC 2748 COPS codec for
// connection-oriented audit agents.
//
// Decoder instances hold one TCP-style byte stream. A Decoder is intended for
// one goroutine at a time; give every concurrent connection its own Decoder.
// Complete frames are returned through Next, so arbitrary one-byte feeds and a
// single whole-packet feed produce the same decoded value or error.
//
// A frame is accepted only after its declared length has arrived. The decoder
// never retains more than one incomplete frame plus one complete result, and a
// declared frame larger than four MiB is rejected.
package cops
