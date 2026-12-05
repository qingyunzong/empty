package dhcp4

import (
	"context"
	"errors"
	"net"
)

// Serve reads RFC 2131 datagrams from conn, processes them and writes replies.
// It blocks until the context is canceled or conn is closed.
func (s *Server) Serve(ctx context.Context, conn *net.UDPConn) error {
	go func() {
		<-ctx.Done()
		_ = conn.Close()
	}()

	buf := make([]byte, MaxPacketLen+64)
	for {
		n, _, err := conn.ReadFromUDP(buf)
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			var ne net.Error
			if errors.As(err, &ne) && ne.Timeout() {
				continue
			}
			return err
		}
		pkt, perr := ParsePacket(buf[:n])
		if perr != nil {
			continue
		}
		reply := s.ServePacket(pkt)
		if reply == nil {
			continue
		}
		wire, werr := reply.Packet.Serialize()
		if werr != nil {
			continue
		}
		dst := &net.UDPAddr{
			IP:   net.IP(reply.Target.AsSlice()),
			Port: reply.Port,
		}
		_, _ = conn.WriteToUDP(wire, dst)
	}
}
