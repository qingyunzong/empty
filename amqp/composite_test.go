package amqp

import "testing"

func TestPerformativeRoundTrip(t *testing.T) {
	remote := UShort(2)
	count := UInt(99)
	cases := []Composite{
		NewOpen("cid"),
		&Begin{
			RemoteChannel:       &remote,
			NextOutgoingID:      5,
			IncomingWindow:      1024,
			OutgoingWindow:      2048,
			HandleMax:           7,
			OfferedCapabilities: []Symbol{"ANON"},
		},
		&Attach{
			Name:                 "link",
			Handle:               3,
			Role:                 RoleSender,
			Source:               NewSource("src"),
			Target:               NewTarget("dst"),
			InitialDeliveryCount: &count,
		},
		NewFlow(500, 9, 800),
		&Transfer{
			Handle:      3,
			DeliveryTag: Binary{1, 2, 3},
			Settled:     true,
			State:       NewAccepted(),
			More:        true,
		},
		&Disposition{Role: RoleReceiver, First: 10, Settled: true, State: NewModified()},
		&Detach{Handle: 3, Closed: true, Error: NewError(Symbol("amqp:internal-error"))},
		NewEnd(),
		&Close{Error: NewError(Symbol("amqp:connection:forced"))},
		&Rejected{Error: NewError(Symbol("amqp:precondition-failed"))},
		&Received{SectionNumber: 2, SectionOffset: 5},
		NewReleased(),
		NewCoordinator(),
	}
	for _, c := range cases {
		raw, err := MarshalValue(c)
		if err != nil {
			t.Fatalf("marshal %T: %v", c, err)
		}
		got, n, err := Decode(raw)
		if err != nil {
			t.Fatalf("decode %T: %v", c, err)
		}
		if n != len(raw) {
			t.Fatalf("%T consumed %d of %d", c, n, len(raw))
		}
		// Re-encode the decoded form and compare bytes for stability.
		raw2, err := MarshalValue(got)
		if err != nil {
			t.Fatalf("re-marshal %T: %v", got, err)
		}
		if string(raw) != string(raw2) {
			t.Fatalf("%T wire drift:\n first %x\n second %x", c, raw, raw2)
		}
	}
}

func TestAttachAttachDecodedFields(t *testing.T) {
	a := &Attach{
		Name:   "l",
		Handle: 1,
		Role:   RoleReceiver,
		Source: &Source{Address: "a", Capabilities: []Symbol{"topic"}},
		Target: &Coordinator{Capabilities: []Symbol{"tx"}},
	}
	raw, err := MarshalValue(a)
	if err != nil {
		t.Fatal(err)
	}
	v, _, err := Decode(raw)
	if err != nil {
		t.Fatal(err)
	}
	got := v.(*Attach)
	if got.Role != RoleReceiver || got.Name != "l" {
		t.Fatalf("attach basics %#v", got)
	}
	if got.Source.Address != "a" || len(got.Source.Capabilities) != 1 {
		t.Fatalf("source decode %#v", got.Source)
	}
	co, ok := got.Target.(*Coordinator)
	if !ok || co.Capabilities[0] != Symbol("tx") {
		t.Fatalf("coordinator decode %#v", got.Target)
	}
}

func TestMessageSections(t *testing.T) {
	props := NewProperties()
	props.MessageID = ULong(1234)
	props.To = "queue:a"
	props.ContentType = Symbol("application/json")
	appProps, err := NewApplicationProperties("k1", "v1", "k2", Long(7))
	if err != nil {
		t.Fatal(err)
	}
	sections := []any{
		NewHeader(),
		NewMessageAnnotations(MustMap(Symbol("x-opt"), Int(1))),
		props,
		appProps,
		NewData([]byte(`{"ok":true}`)),
		NewAmqpValue("value"),
		NewAmqpSequence(List{Int(1), Int(2)}),
		NewFooter(MustMap(Symbol("f"), Binary{9})),
	}
	var wire []byte
	for _, s := range sections {
		wire, err = Marshal(wire, s)
		if err != nil {
			t.Fatalf("marshal section %T: %v", s, err)
		}
	}

	off := 0
	decoded := 0
	for off < len(wire) {
		v, n, err := Decode(wire[off:])
		if err != nil {
			t.Fatal(err)
		}
		off += n
		decoded++
		switch c := v.(type) {
		case *Properties:
			if c.To != "queue:a" || c.ContentType != Symbol("application/json") {
				t.Fatalf("properties decode %#v", c)
			}
		case *ApplicationProperties:
			if v, ok := c.Content.Lookup("k2"); !ok || v != Long(7) {
				t.Fatalf("app props %#v", c)
			}
		}
	}
	if decoded != len(sections) {
		t.Fatalf("decoded %d sections want %d", decoded, len(sections))
	}
}

func TestSASLRoundTrip(t *testing.T) {
	init := NewSASLInit(Symbol("ANONYMOUS"))
	init.Hostname = "host"
	raw, err := MarshalValue(init)
	if err != nil {
		t.Fatal(err)
	}
	v, _, err := Decode(raw)
	if err != nil {
		t.Fatal(err)
	}
	got := v.(*SASLInit)
	if got.Mechanism != Symbol("ANONYMOUS") || got.Hostname != "host" {
		t.Fatalf("sasl init %#v", got)
	}

	outcome := NewSASLOutcome(SASLOk)
	raw, err = MarshalValue(outcome)
	if err != nil {
		t.Fatal(err)
	}
	if _, _, err = Decode(raw); err != nil {
		t.Fatal(err)
	}
}

func TestApplicationPropertiesStringKeys(t *testing.T) {
	if _, err := NewApplicationProperties(Symbol("bad"), 1); err == nil {
		t.Fatal("accepted non-string key")
	}
}
