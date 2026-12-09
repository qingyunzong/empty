package fdfsproto_test

import (
	"fmt"
	"io"
	"net"

	"prescreen.local/ps-21ac85ed92/fdfsproto"
)

// Example shows a bypass gateway loop: one Decoder per connection, bounded
// reads, strict group/metadata validation per frame.
func Example() {
	server, client := net.Pipe()
	defer server.Close()
	defer client.Close()

	go func() {
		body, _ := fdfsproto.AppendGroupName(nil, "group1")
		var mb fdfsproto.MetaDataBuilder
		_ = mb.Add("filename", "wKgBaF.jpg")
		body = append(body, mb.Bytes()...)
		frame, _ := fdfsproto.AppendFrame(nil, fdfsproto.CmdSetMetaData, 0, body)
		// Deliver the frame in two awkward fragments to prove
		// fragmentation equivalence.
		_, _ = client.Write(frame[:7])
		_, _ = client.Write(frame[7:])
	}()

	dec := fdfsproto.NewDecoder(func(h fdfsproto.Header, body []byte) error {
		group, err := fdfsproto.ParseGroupName(body[:fdfsproto.GroupNameLen])
		if err != nil {
			return err
		}
		fmt.Printf("cmd=%d status=%d group=%s\n", h.Cmd, h.Status, group)
		return fdfsproto.ParseMetaData(body[fdfsproto.GroupNameLen:], func(k, v []byte) bool {
			fmt.Printf("  meta %s=%s\n", k, v)
			return true
		})
	})

	buf := make([]byte, 64<<10)
	for {
		n, err := server.Read(buf)
		if err != nil {
			if err != io.EOF {
				fmt.Println("read:", err)
			}
			return
		}
		if err := dec.Feed(buf[:n]); err != nil {
			fmt.Println("protocol error:", err)
			return
		}
		if dec.Buffered() == 0 {
			return // demo: stop after the complete frame
		}
	}
	// Unordered output:
	// cmd=13 status=0 group=group1
	//   meta filename=wKgBaF.jpg
}
