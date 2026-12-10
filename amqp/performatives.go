package amqp

// DeliveryState is implemented by the terminal/non-terminal outcomes.
type DeliveryState interface {
	Composite
	deliveryStateMarker()
}

// Role identifies the link endpoint role (spec 2.8.2).
type Role bool

const (
	RoleSender   Role = false
	RoleReceiver Role = true
)

// SenderSettleMode (spec 2.8.2).
type SenderSettleMode UByte

const (
	SenderSettleUnsettled SenderSettleMode = 0
	SenderSettleSettled   SenderSettleMode = 1
	SenderSettleMixed     SenderSettleMode = 2
)

// ReceiverSettleMode (spec 2.8.2).
type ReceiverSettleMode UByte

const (
	ReceiverSettleFirst  ReceiverSettleMode = 0
	ReceiverSettleSecond ReceiverSettleMode = 1
)

// Open performative (spec 2.7.1).
type Open struct {
	ContainerID         string
	Hostname            string
	MaxFrameSize        UInt
	ChannelMax          UShort
	IdleTimeout         UInt
	OutgoingLocals      []Symbol
	IncomingLocals      []Symbol
	OfferedCapabilities []Symbol
	DesiredCapabilities []Symbol
	Properties          Map
}

// NewOpen creates an Open with the mandatory container-id and spec defaults.
func NewOpen(containerID string) *Open {
	return &Open{
		ContainerID:  containerID,
		MaxFrameSize: UInt(defaultMaxFrame),
		ChannelMax:   UShort(65535),
	}
}

func (o *Open) Descriptor() ULong { return DescOpen }

func (o *Open) Fields() ([]any, error) {
	out := []any{
		o.ContainerID,
		nilIfEmpty(o.Hostname),
		o.MaxFrameSize,
		o.ChannelMax,
		nilIfZeroU(o.IdleTimeout),
		symbolsOrNil(o.OutgoingLocals),
		symbolsOrNil(o.IncomingLocals),
		symbolsOrNil(o.OfferedCapabilities),
		symbolsOrNil(o.DesiredCapabilities),
		mapOrNil(o.Properties),
	}
	return trimFields(out), nil
}

func (o *Open) UnmarshalAMQP(list List) error {
	var err error
	if o.ContainerID, err = fString(list, 0, "open.container-id"); err != nil {
		return err
	}
	if o.Hostname, err = fString(list, 1, "open.hostname"); err != nil {
		return err
	}
	if o.MaxFrameSize, err = fUInt(list, 2, "open.max-frame-size"); err != nil {
		return err
	}
	if o.ChannelMax, err = fUShort(list, 3, "open.channel-max"); err != nil {
		return err
	}
	if o.IdleTimeout, err = fUInt(list, 4, "open.idle-time-out"); err != nil {
		return err
	}
	if o.OutgoingLocals, err = fSymbolArray(list, 5, "open.outgoing-locales"); err != nil {
		return err
	}
	if o.IncomingLocals, err = fSymbolArray(list, 6, "open.incoming-locales"); err != nil {
		return err
	}
	if o.OfferedCapabilities, err = fSymbolArray(list, 7, "open.offered-capabilities"); err != nil {
		return err
	}
	if o.DesiredCapabilities, err = fSymbolArray(list, 8, "open.desired-capabilities"); err != nil {
		return err
	}
	o.Properties, err = fMap(list, 9, "open.properties")
	return err
}

// Begin performative (spec 2.7.2).
type Begin struct {
	RemoteChannel       *UShort
	NextOutgoingID      TransferNumber
	IncomingWindow      UInt
	OutgoingWindow      UInt
	HandleMax           ULong
	OfferedCapabilities []Symbol
	DesiredCapabilities []Symbol
	Properties          Map
}

// TransferNumber is the AMQP transfer-number (sequence-no) type.
type TransferNumber UInt

// NewBegin creates a Begin with the mandatory sequence/window fields.
func NewBegin(nextOutgoingID TransferNumber, incomingWindow, outgoingWindow UInt) *Begin {
	return &Begin{
		NextOutgoingID: nextOutgoingID,
		IncomingWindow: incomingWindow,
		OutgoingWindow: outgoingWindow,
		HandleMax:      ULong(0xffffffffffffffff),
	}
}

func (b *Begin) Descriptor() ULong { return DescBegin }

func (b *Begin) Fields() ([]any, error) {
	var remote any
	if b.RemoteChannel != nil {
		remote = *b.RemoteChannel
	}
	out := []any{
		remote,
		UInt(b.NextOutgoingID),
		b.IncomingWindow,
		b.OutgoingWindow,
		b.HandleMax,
		symbolsOrNil(b.OfferedCapabilities),
		symbolsOrNil(b.DesiredCapabilities),
		mapOrNil(b.Properties),
	}
	return trimFields(out), nil
}

func (b *Begin) UnmarshalAMQP(list List) error {
	v, ok := fieldAt(list, 0)
	if ok {
		ch, err := asType[UShort](v, "begin.remote-channel")
		if err != nil {
			return err
		}
		b.RemoteChannel = &ch
	} else {
		b.RemoteChannel = nil
	}
	n, err := fUInt(list, 1, "begin.next-outgoing-id")
	if err != nil {
		return err
	}
	b.NextOutgoingID = TransferNumber(n)
	if b.IncomingWindow, err = fUInt(list, 2, "begin.incoming-window"); err != nil {
		return err
	}
	if b.OutgoingWindow, err = fUInt(list, 3, "begin.outgoing-window"); err != nil {
		return err
	}
	if b.HandleMax, err = fULong(list, 4, "begin.handle-max"); err != nil {
		return err
	}
	if b.OfferedCapabilities, err = fSymbolArray(list, 5, "begin.offered-capabilities"); err != nil {
		return err
	}
	if b.DesiredCapabilities, err = fSymbolArray(list, 6, "begin.desired-capabilities"); err != nil {
		return err
	}
	b.Properties, err = fMap(list, 7, "begin.properties")
	return err
}

// Attach performative (spec 2.7.3).
type Attach struct {
	Name                 string
	Handle               ULong
	Role                 Role
	SenderSettleMode     SenderSettleMode
	ReceiverSettleMode   ReceiverSettleMode
	Source               *Source
	Target               any // *Target, *Coordinator, or nil
	Unsettled            Map
	IncompleteUnsettled  bool
	InitialDeliveryCount *UInt
	MaxMessageSize       ULong
	OfferedCapabilities  []Symbol
	DesiredCapabilities  []Symbol
	Properties           Map
}

// NewAttach creates an Attach with its mandatory name, handle and role.
func NewAttach(name string, handle ULong, role Role) *Attach {
	return &Attach{
		Name:                name,
		Handle:              handle,
		Role:                role,
		SenderSettleMode:    SenderSettleUnsettled,
		ReceiverSettleMode:  ReceiverSettleFirst,
		IncompleteUnsettled: false,
		MaxMessageSize:      0,
	}
}

func (a *Attach) Descriptor() ULong { return DescAttach }

func (a *Attach) Fields() ([]any, error) {
	var initCount any
	if a.InitialDeliveryCount != nil {
		initCount = *a.InitialDeliveryCount
	}
	out := []any{
		a.Name,
		a.Handle,
		bool(a.Role),
		UByte(a.SenderSettleMode),
		UByte(a.ReceiverSettleMode),
		a.Source,
		a.Target,
		mapOrNil(a.Unsettled),
		a.IncompleteUnsettled,
		initCount,
		nilIfZeroU64(a.MaxMessageSize),
		symbolsOrNil(a.OfferedCapabilities),
		symbolsOrNil(a.DesiredCapabilities),
		mapOrNil(a.Properties),
	}
	return trimFields(out), nil
}

func (a *Attach) UnmarshalAMQP(list List) error {
	var err error
	if a.Name, err = fString(list, 0, "attach.name"); err != nil {
		return err
	}
	if a.Handle, err = fULong(list, 1, "attach.handle"); err != nil {
		return err
	}
	role, err := fBool(list, 2, "attach.role")
	if err != nil {
		return err
	}
	a.Role = Role(role)
	mode, err := fUByte(list, 3, "attach.snd-settle-mode")
	if err != nil {
		return err
	}
	a.SenderSettleMode = SenderSettleMode(mode)
	rmode, err := fUByte(list, 4, "attach.rcv-settle-mode")
	if err != nil {
		return err
	}
	a.ReceiverSettleMode = ReceiverSettleMode(rmode)

	a.Source, err = fComposite(list, 5, "attach.source", func() *Source { return &Source{} })
	if err != nil {
		return err
	}
	v, ok := fieldAt(list, 6)
	if ok {
		switch t := v.(type) {
		case *Target:
			a.Target = t
		case *Coordinator:
			a.Target = t
		case *Described:
			switch t.Descriptor {
			case DescTarget:
				tgt := &Target{}
				if err := tgt.UnmarshalAMQP(t.Value.(List)); err != nil {
					return err
				}
				a.Target = tgt
			case DescCoordinator:
				co := &Coordinator{}
				if err := co.UnmarshalAMQP(t.Value.(List)); err != nil {
					return err
				}
				a.Target = co
			default:
				a.Target = t
			}
		default:
			return codecError("attach.target: unsupported type %T", v)
		}
	} else {
		a.Target = nil
	}

	if a.Unsettled, err = fMap(list, 7, "attach.unsettled"); err != nil {
		return err
	}
	if a.IncompleteUnsettled, err = fBool(list, 8, "attach.incomplete-unsettled"); err != nil {
		return err
	}
	if iv, present := fieldAt(list, 9); present {
		c, err := asType[UInt](iv, "attach.initial-delivery-count")
		if err != nil {
			return err
		}
		a.InitialDeliveryCount = &c
	} else {
		a.InitialDeliveryCount = nil
	}
	if a.MaxMessageSize, err = fULong(list, 10, "attach.max-message-size"); err != nil {
		return err
	}
	if a.OfferedCapabilities, err = fSymbolArray(list, 11, "attach.offered-capabilities"); err != nil {
		return err
	}
	if a.DesiredCapabilities, err = fSymbolArray(list, 12, "attach.desired-capabilities"); err != nil {
		return err
	}
	a.Properties, err = fMap(list, 13, "attach.properties")
	return err
}
