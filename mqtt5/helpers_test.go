package mqtt5

import "bytes"

func u8p(v uint8) *uint8    { return &v }
func u16p(v uint16) *uint16 { return &v }
func u32p(v uint32) *uint32 { return &v }
func strp(s string) *string { return &s }

func samplePackets() []*Packet {
	return []*Packet{
		{
			Header:  FixedHeader{Type: TypeConnect},
			Connect: sampleConnect(),
		},
		{
			Header: FixedHeader{Type: TypeConnAck},
			ConnAck: &ConnAck{
				SessionPresent: true,
				ReasonCode:     ReasonSuccess,
				Properties:     &Properties{AssignedClientIdentifier: strp("client-1"), TopicAliasMaximum: u16p(10)},
			},
		},
		{
			Header: FixedHeader{Type: TypePublish, Flags: 0x0D},
			Publish: &Publish{
				Dup: true, QoS: 2, Retain: true,
				Topic:    "a/b/c",
				PacketID: 42,
				Payload:  []byte("hello"),
				Properties: &Properties{
					MessageExpiryInterval: u32p(10),
					TopicAlias:            u16p(7),
					UserProperty:          []UserProperty{{Key: "a", Value: "1"}, {Key: "b", Value: "2"}},
					CorrelationData:       []byte{},
				},
			},
		},
		{
			Header:  FixedHeader{Type: TypePublish},
			Publish: &Publish{QoS: 0, Topic: "q0", Payload: []byte("x"), Properties: &Properties{}},
		},
		{Header: FixedHeader{Type: TypePubAck}, PubAck: &Ack{PacketID: 1, ShortForm: true}},
		{Header: FixedHeader{Type: TypePubRel, Flags: 0x02}, PubRel: &Ack{PacketID: 9, ReasonCode: ReasonSuccess, Properties: &Properties{ReasonString: strp("ok")}}},
		{Header: FixedHeader{Type: TypePubComp}, PubComp: &Ack{PacketID: 3, ReasonCode: ReasonPacketIdentifierNotFound, Properties: &Properties{}}},
		{
			Header: FixedHeader{Type: TypeSubscribe, Flags: 0x02},
			Subscribe: &Subscribe{
				PacketID: 5,
				Properties: &Properties{
					SubscriptionIdentifier: []uint32{1, 2, 268435455},
					UserProperty:           []UserProperty{{Key: "s", Value: "t"}},
				},
				Subscriptions: []Subscription{
					{TopicFilter: "x/+", QoS: 1, NoLocal: true, RetainHandling: 2},
					{TopicFilter: "y/#", QoS: 2, RetainAsPublished: true},
				},
			},
		},
		{
			Header: FixedHeader{Type: TypeSubAck},
			SubAck: &SubAck{
				PacketID:    5,
				ReasonCodes: []ReasonCode{ReasonGrantedQoS0, ReasonGrantedQoS2, ReasonUnspecifiedError},
				Properties:  &Properties{ReasonString: strp("partial")},
			},
		},
		{Header: FixedHeader{Type: TypeUnsubscribe, Flags: 0x02}, Unsubscribe: &Unsubscribe{PacketID: 8, TopicFilters: []string{"a/b", "c/d"}, Properties: &Properties{}}},
		{Header: FixedHeader{Type: TypeUnsubAck}, UnsubAck: &UnsubAck{PacketID: 8, ReasonCodes: []ReasonCode{ReasonSuccess, ReasonNoSubscriptionExisted}, Properties: &Properties{}}},
		{Header: FixedHeader{Type: TypePingReq}, PingReq: &struct{}{}},
		{Header: FixedHeader{Type: TypePingResp}, PingResp: &struct{}{}},
		{Header: FixedHeader{Type: TypeDisconnect}, Disconnect: &Disconnect{ShortForm: true}},
		{Header: FixedHeader{Type: TypeDisconnect}, Disconnect: &Disconnect{ReasonCode: ReasonSessionTakenOver, Properties: &Properties{SessionExpiryInterval: u32p(0)}}},
		{Header: FixedHeader{Type: TypeAuth}, Auth: &Auth{ShortForm: true}},
		{
			Header: FixedHeader{Type: TypeAuth},
			Auth: &Auth{
				ReasonCode: ReasonContinueAuthentication,
				Properties: &Properties{
					AuthenticationMethod: strp("SCRAM-SHA-256"),
					AuthenticationData:   []byte("challenge"),
				},
			},
		},
	}
}

func sampleConnect() *Connect {
	return &Connect{
		CleanStart: true,
		KeepAlive:  30,
		ClientID:   "client-1",
		Properties: &Properties{
			SessionExpiryInterval: u32p(60),
			ReceiveMaximum:        u16p(100),
			MaximumPacketSize:     u32p(1 << 20),
			UserProperty:          []UserProperty{{Key: "k", Value: "v"}},
		},
		Will: &Will{
			QoS:     1,
			Topic:   "will/topic",
			Payload: []byte("bye"),
			Properties: &Properties{
				WillDelayInterval:      u32p(5),
				PayloadFormatIndicator: u8p(1),
				ContentType:            strp("text/plain"),
			},
		},
		Username: strp("user"),
		Password: []byte("pass"),
	}
}

// frame wraps a body in a fixed header with the given first byte.
func frame(first byte, body []byte) []byte {
	out := []byte{first}
	out, _ = appendVBI(out, uint32(len(body)))
	return append(out, body...)
}

// connectLike wraps a hand-built CONNECT body.
func connectLike(emit func(*bytes.Buffer)) []byte {
	var b bytes.Buffer
	emit(&b)
	return frame(0x10, b.Bytes())
}

// pubFrame builds a PUBLISH packet with explicit flags and body.
func pubFrame(flags byte, body []byte) []byte {
	return frame(0x30|flags, body)
}

func strField(s string) []byte {
	out := []byte{byte(len(s) >> 8), byte(len(s))}
	return append(out, s...)
}
