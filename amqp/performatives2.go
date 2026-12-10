package amqp

// Flow performative (spec 2.7.4).
type Flow struct {
	NextIncomingID *UInt
	IncomingWindow UInt
	NextOutgoingID TransferNumber
	OutgoingWindow UInt
	Handle         *ULong
	DeliveryCount  *UInt
	LinkCredit     *UInt
	Available      *UInt
	Drain          bool
	Echo           bool
	Properties     Map
}

// NewFlow creates a session-level Flow with the mandatory window fields.
func NewFlow(incomingWindow UInt, nextOutgoingID TransferNumber, outgoingWindow UInt) *Flow {
	return &Flow{
		IncomingWindow: incomingWindow,
		NextOutgoingID: nextOutgoingID,
		OutgoingWindow: outgoingWindow,
	}
}

func (f *Flow) Descriptor() ULong { return DescFlow }

func (f *Flow) Fields() ([]any, error) {
	var nid, handle, count, credit, avail any
	if f.NextIncomingID != nil {
		nid = *f.NextIncomingID
	}
	if f.Handle != nil {
		handle = *f.Handle
	}
	if f.DeliveryCount != nil {
		count = *f.DeliveryCount
	}
	if f.LinkCredit != nil {
		credit = *f.LinkCredit
	}
	if f.Available != nil {
		avail = *f.Available
	}
	out := []any{
		nid,
		f.IncomingWindow,
		UInt(f.NextOutgoingID),
		f.OutgoingWindow,
		handle,
		count,
		credit,
		avail,
		f.Drain,
		f.Echo,
		mapOrNil(f.Properties),
	}
	return trimFields(out), nil
}

func (f *Flow) UnmarshalAMQP(list List) error {
	var err error
	if f.NextIncomingID, err = fOptUInt(list, 0, "flow.next-incoming-id"); err != nil {
		return err
	}
	if f.IncomingWindow, err = fUInt(list, 1, "flow.incoming-window"); err != nil {
		return err
	}
	n, err := fUInt(list, 2, "flow.next-outgoing-id")
	if err != nil {
		return err
	}
	f.NextOutgoingID = TransferNumber(n)
	if f.OutgoingWindow, err = fUInt(list, 3, "flow.outgoing-window"); err != nil {
		return err
	}
	if f.Handle, err = fOptULong(list, 4, "flow.handle"); err != nil {
		return err
	}
	if f.DeliveryCount, err = fOptUInt(list, 5, "flow.delivery-count"); err != nil {
		return err
	}
	if f.LinkCredit, err = fOptUInt(list, 6, "flow.link-credit"); err != nil {
		return err
	}
	if f.Available, err = fOptUInt(list, 7, "flow.available"); err != nil {
		return err
	}
	if f.Drain, err = fBool(list, 8, "flow.drain"); err != nil {
		return err
	}
	if f.Echo, err = fBool(list, 9, "flow.echo"); err != nil {
		return err
	}
	f.Properties, err = fMap(list, 10, "flow.properties")
	return err
}

// Transfer performative (spec 2.7.5).
type Transfer struct {
	Handle        ULong
	DeliveryID    *UInt
	DeliveryTag   Binary
	MessageFormat *UInt
	Settled       bool
	More          bool
	RSV1          byte
	State         DeliveryState
	Resume        bool
	Aborted       bool
	Batchable     bool
}

// NewTransfer creates a Transfer with the mandatory handle.
func NewTransfer(handle ULong) *Transfer {
	return &Transfer{Handle: handle}
}

func (t *Transfer) Descriptor() ULong { return DescTransfer }

func (t *Transfer) Fields() ([]any, error) {
	var did, format any
	if t.DeliveryID != nil {
		did = *t.DeliveryID
	}
	if t.MessageFormat != nil {
		format = *t.MessageFormat
	}
	out := []any{
		t.Handle,
		did,
		nilIfEmptyBinary(t.DeliveryTag),
		format,
		t.Settled,
		t.More,
		UByte(t.RSV1),
		t.State,
		t.Resume,
		t.Aborted,
		t.Batchable,
	}
	return trimFields(out), nil
}

func (t *Transfer) UnmarshalAMQP(list List) error {
	var err error
	if t.Handle, err = fULong(list, 0, "transfer.handle"); err != nil {
		return err
	}
	if t.DeliveryID, err = fOptUInt(list, 1, "transfer.delivery-id"); err != nil {
		return err
	}
	if t.DeliveryTag, err = fBinary(list, 2, "transfer.delivery-tag"); err != nil {
		return err
	}
	if t.MessageFormat, err = fOptUInt(list, 3, "transfer.message-format"); err != nil {
		return err
	}
	if t.Settled, err = fBool(list, 4, "transfer.settled"); err != nil {
		return err
	}
	if t.More, err = fBool(list, 5, "transfer.more"); err != nil {
		return err
	}
	rsv, err := fUByte(list, 6, "transfer.rsv1")
	if err != nil {
		return err
	}
	t.RSV1 = byte(rsv)
	if t.State, err = fDeliveryState(list, 7, "transfer.state"); err != nil {
		return err
	}
	if t.Resume, err = fBool(list, 8, "transfer.resume"); err != nil {
		return err
	}
	if t.Aborted, err = fBool(list, 9, "transfer.aborted"); err != nil {
		return err
	}
	t.Batchable, err = fBool(list, 10, "transfer.batchable")
	return err
}

// Disposition performative (spec 2.7.6).
type Disposition struct {
	Role      Role
	First     UInt
	Last      *UInt
	Settled   bool
	State     DeliveryState
	Batchable bool
}

// NewDisposition creates a Disposition with its mandatory role and first id.
func NewDisposition(role Role, first UInt) *Disposition {
	return &Disposition{Role: role, First: first}
}

func (d *Disposition) Descriptor() ULong { return DescDisposition }

func (d *Disposition) Fields() ([]any, error) {
	var last any
	if d.Last != nil {
		last = *d.Last
	}
	out := []any{
		bool(d.Role),
		d.First,
		last,
		d.Settled,
		d.State,
		d.Batchable,
	}
	return trimFields(out), nil
}

func (d *Disposition) UnmarshalAMQP(list List) error {
	role, err := fBool(list, 0, "disposition.role")
	if err != nil {
		return err
	}
	d.Role = Role(role)
	if d.First, err = fUInt(list, 1, "disposition.first"); err != nil {
		return err
	}
	if d.Last, err = fOptUInt(list, 2, "disposition.last"); err != nil {
		return err
	}
	if d.Settled, err = fBool(list, 3, "disposition.settled"); err != nil {
		return err
	}
	if d.State, err = fDeliveryState(list, 4, "disposition.state"); err != nil {
		return err
	}
	d.Batchable, err = fBool(list, 5, "disposition.batchable")
	return err
}

// Detach performative (spec 2.7.7).
type Detach struct {
	Handle ULong
	Closed bool
	Error  *Error
}

// NewDetach creates a Detach with the mandatory handle.
func NewDetach(handle ULong) *Detach { return &Detach{Handle: handle} }

func (d *Detach) Descriptor() ULong { return DescDetach }

func (d *Detach) Fields() ([]any, error) {
	return trimFields([]any{d.Handle, d.Closed, d.Error}), nil
}

func (d *Detach) UnmarshalAMQP(list List) error {
	var err error
	if d.Handle, err = fULong(list, 0, "detach.handle"); err != nil {
		return err
	}
	if d.Closed, err = fBool(list, 1, "detach.closed"); err != nil {
		return err
	}
	d.Error, err = fComposite(list, 2, "detach.error", func() *Error { return &Error{} })
	return err
}

// End performative (spec 2.7.8).
type End struct {
	Error *Error
}

// NewEnd creates an empty End performative.
func NewEnd() *End { return &End{} }

func (e *End) Descriptor() ULong { return DescEnd }

func (e *End) Fields() ([]any, error) {
	return trimFields([]any{e.Error}), nil
}

func (e *End) UnmarshalAMQP(list List) error {
	var err error
	e.Error, err = fComposite(list, 0, "end.error", func() *Error { return &Error{} })
	return err
}

// Close performative (spec 2.7.9).
type Close struct {
	Error *Error
}

// NewClose creates an empty Close performative.
func NewClose() *Close { return &Close{} }

func (c *Close) Descriptor() ULong { return DescClose }

func (c *Close) Fields() ([]any, error) {
	return trimFields([]any{c.Error}), nil
}

func (c *Close) UnmarshalAMQP(list List) error {
	var err error
	c.Error, err = fComposite(list, 0, "close.error", func() *Error { return &Error{} })
	return err
}

// Error composite (spec 2.8.17).
type Error struct {
	Condition   Symbol
	Description string
	Info        Map
}

// NewError creates an Error with the mandatory condition symbol.
func NewError(condition Symbol) *Error { return &Error{Condition: condition} }

func (e *Error) Descriptor() ULong { return DescError }

func (e *Error) Fields() ([]any, error) {
	return trimFields([]any{e.Condition, nilIfEmpty(e.Description), mapOrNil(e.Info)}), nil
}

func (e *Error) UnmarshalAMQP(list List) error {
	var err error
	if e.Condition, err = fSymbol(list, 0, "error.condition"); err != nil {
		return err
	}
	if e.Description, err = fString(list, 1, "error.description"); err != nil {
		return err
	}
	e.Info, err = fMap(list, 2, "error.info")
	return err
}
