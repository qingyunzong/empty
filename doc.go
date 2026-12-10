// Package binlog implements a streaming decoder for MySQL binary log version 4
// event streams.
//
// The decoder accepts arbitrarily split byte slices. A frame may be delivered
// one byte at a time or together with thousands of other events. Incomplete
// frames are buffered until more data arrives, while every malformed length,
// bitmap, post-header table, and checksum is converted into an error instead of
// a panic or an out-of-bounds slice.
//
// Events returned by Decoder.Feed own their bytes and remain valid for the
// lifetime of the event. The decoder itself is not safe for concurrent use;
// independent decoders may be used from independent goroutines.
package binlog
