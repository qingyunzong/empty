package bgp

import "fmt"

// Notification is a BGP NOTIFICATION message.
type Notification struct {
	Code    uint8
	Subcode uint8
	Data    []byte
}

func (Notification) Type() Type { return NotificationMsg }

func unmarshalNotification(body []byte) (Message, error) {
	if len(body) < 2 {
		return nil, fmt.Errorf("%w: NOTIFICATION needs code and subcode, have %d bytes",
			ErrTruncated, len(body))
	}
	return Notification{
		Code:    body[0],
		Subcode: body[1],
		Data:    append([]byte(nil), body[2:]...),
	}, nil
}

func (n Notification) marshalBody() ([]byte, error) {
	out := make([]byte, 0, 2+len(n.Data))
	out = append(out, n.Code, n.Subcode)
	return append(out, n.Data...), nil
}

// Keepalive is a BGP KEEPALIVE message (header only).
type Keepalive struct{}

func (Keepalive) Type() Type { return KeepaliveMsg }

func (Keepalive) marshalBody() ([]byte, error) { return nil, nil }
