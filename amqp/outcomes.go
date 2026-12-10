package amqp

// Received outcome (spec 3.4.4).
type Received struct {
	SectionNumber UInt
	SectionOffset ULong
}

// NewReceived creates a Received outcome.
func NewReceived(sectionNumber UInt, sectionOffset ULong) *Received {
	return &Received{SectionNumber: sectionNumber, SectionOffset: sectionOffset}
}

func (r *Received) Descriptor() ULong    { return DescReceived }
func (r *Received) deliveryStateMarker() {}

func (r *Received) Fields() ([]any, error) {
	return trimFields([]any{r.SectionNumber, r.SectionOffset}), nil
}

func (r *Received) UnmarshalAMQP(list List) error {
	var err error
	if r.SectionNumber, err = fUInt(list, 0, "received.section-number"); err != nil {
		return err
	}
	r.SectionOffset, err = fULong(list, 1, "received.section-offset")
	return err
}

// Accepted outcome (spec 3.4.2).
type Accepted struct{}

// NewAccepted creates an Accepted outcome.
func NewAccepted() *Accepted { return &Accepted{} }

func (a *Accepted) Descriptor() ULong        { return DescAccepted }
func (a *Accepted) deliveryStateMarker()     {}
func (a *Accepted) Fields() ([]any, error)   { return nil, nil }
func (a *Accepted) UnmarshalAMQP(List) error { return nil }

// Rejected outcome (spec 3.4.3).
type Rejected struct {
	Error *Error
}

// NewRejected creates a Rejected outcome.
func NewRejected() *Rejected { return &Rejected{} }

func (r *Rejected) Descriptor() ULong    { return DescRejected }
func (r *Rejected) deliveryStateMarker() {}

func (r *Rejected) Fields() ([]any, error) {
	return trimFields([]any{r.Error}), nil
}

func (r *Rejected) UnmarshalAMQP(list List) error {
	var err error
	r.Error, err = fComposite(list, 0, "rejected.error", func() *Error { return &Error{} })
	return err
}

// Released outcome (spec 3.4.5).
type Released struct{}

// NewReleased creates a Released outcome.
func NewReleased() *Released { return &Released{} }

func (r *Released) Descriptor() ULong        { return DescReleased }
func (r *Released) deliveryStateMarker()     {}
func (r *Released) Fields() ([]any, error)   { return nil, nil }
func (r *Released) UnmarshalAMQP(List) error { return nil }

// Modified outcome (spec 3.4.6).
type Modified struct {
	DeliveryFailed     bool
	UndeliverableHere  bool
	MessageAnnotations Map
}

// NewModified creates a Modified outcome.
func NewModified() *Modified { return &Modified{} }

func (m *Modified) Descriptor() ULong    { return DescModified }
func (m *Modified) deliveryStateMarker() {}

func (m *Modified) Fields() ([]any, error) {
	return trimFields([]any{m.DeliveryFailed, m.UndeliverableHere, mapOrNil(m.MessageAnnotations)}), nil
}

func (m *Modified) UnmarshalAMQP(list List) error {
	var err error
	if m.DeliveryFailed, err = fBool(list, 0, "modified.delivery-failed"); err != nil {
		return err
	}
	if m.UndeliverableHere, err = fBool(list, 1, "modified.undeliverable-here"); err != nil {
		return err
	}
	m.MessageAnnotations, err = fMap(list, 2, "modified.message-annotations")
	return err
}

// Terminus durabilities (spec 3.5.1).
const (
	DurabilityNone          UByte = 0
	DurabilityConfiguration UByte = 1
	DurabilityUnsettled     UByte = 2
)

// Terminus expiry policies.
const (
	ExpiryLinkDetach      Symbol = "link-detach"
	ExpirySessionEnd      Symbol = "session-end"
	ExpiryConnectionClose Symbol = "connection-close"
	ExpiryNever           Symbol = "never"
)

// Distribution modes.
const (
	DistributionModeMove Symbol = "move"
	DistributionModeCopy Symbol = "copy"
)

// Source terminus (spec 3.5.3).
type Source struct {
	Address               string
	Durable               UByte
	ExpiryPolicy          Symbol
	Timeout               UInt
	Dynamic               bool
	DynamicNodeProperties Map
	DistributionMode      Symbol
	Filter                Map
	DefaultOutcome        DeliveryState
	Outcomes              []Symbol
	Capabilities          []Symbol
}

// NewSource creates a Source with the given address and spec defaults.
func NewSource(address string) *Source {
	return &Source{Address: address, Durable: DurabilityNone, ExpiryPolicy: ExpirySessionEnd}
}

func (s *Source) Descriptor() ULong { return DescSource }

func (s *Source) Fields() ([]any, error) {
	out := []any{
		nilIfEmpty(s.Address),
		s.Durable,
		s.ExpiryPolicy,
		nilIfZeroU(s.Timeout),
		s.Dynamic,
		mapOrNil(s.DynamicNodeProperties),
		s.DistributionMode,
		mapOrNil(s.Filter),
		s.DefaultOutcome,
		symbolsOrNil(s.Outcomes),
		symbolsOrNil(s.Capabilities),
	}
	return trimFields(out), nil
}

func (s *Source) UnmarshalAMQP(list List) error {
	var err error
	if s.Address, err = fString(list, 0, "source.address"); err != nil {
		return err
	}
	if s.Durable, err = fUByte(list, 1, "source.durable"); err != nil {
		return err
	}
	if s.ExpiryPolicy, err = fSymbol(list, 2, "source.expiry-policy"); err != nil {
		return err
	}
	if s.Timeout, err = fUInt(list, 3, "source.timeout"); err != nil {
		return err
	}
	if s.Dynamic, err = fBool(list, 4, "source.dynamic"); err != nil {
		return err
	}
	if s.DynamicNodeProperties, err = fMap(list, 5, "source.dynamic-node-properties"); err != nil {
		return err
	}
	if s.DistributionMode, err = fSymbol(list, 6, "source.distribution-mode"); err != nil {
		return err
	}
	if s.Filter, err = fMap(list, 7, "source.filter"); err != nil {
		return err
	}
	if s.DefaultOutcome, err = fDeliveryState(list, 8, "source.default-outcome"); err != nil {
		return err
	}
	if s.Outcomes, err = fSymbolArray(list, 9, "source.outcomes"); err != nil {
		return err
	}
	s.Capabilities, err = fSymbolArray(list, 10, "source.capabilities")
	return err
}

// Target terminus (spec 3.5.4).
type Target struct {
	Address               string
	Durable               UByte
	ExpiryPolicy          Symbol
	Timeout               UInt
	Dynamic               bool
	DynamicNodeProperties Map
	Capabilities          []Symbol
}

// NewTarget creates a Target with the given address and spec defaults.
func NewTarget(address string) *Target {
	return &Target{Address: address, Durable: DurabilityNone, ExpiryPolicy: ExpirySessionEnd}
}

func (t *Target) Descriptor() ULong { return DescTarget }

func (t *Target) Fields() ([]any, error) {
	out := []any{
		nilIfEmpty(t.Address),
		t.Durable,
		t.ExpiryPolicy,
		nilIfZeroU(t.Timeout),
		t.Dynamic,
		mapOrNil(t.DynamicNodeProperties),
		symbolsOrNil(t.Capabilities),
	}
	return trimFields(out), nil
}

func (t *Target) UnmarshalAMQP(list List) error {
	var err error
	if t.Address, err = fString(list, 0, "target.address"); err != nil {
		return err
	}
	if t.Durable, err = fUByte(list, 1, "target.durable"); err != nil {
		return err
	}
	if t.ExpiryPolicy, err = fSymbol(list, 2, "target.expiry-policy"); err != nil {
		return err
	}
	if t.Timeout, err = fUInt(list, 3, "target.timeout"); err != nil {
		return err
	}
	if t.Dynamic, err = fBool(list, 4, "target.dynamic"); err != nil {
		return err
	}
	if t.DynamicNodeProperties, err = fMap(list, 5, "target.dynamic-node-properties"); err != nil {
		return err
	}
	t.Capabilities, err = fSymbolArray(list, 6, "target.capabilities")
	return err
}

// Coordinator terminus for transaction controllers (spec 4.5.3.1).
type Coordinator struct {
	Capabilities []Symbol
}

// NewCoordinator creates a Coordinator terminus.
func NewCoordinator() *Coordinator { return &Coordinator{} }

func (c *Coordinator) Descriptor() ULong { return DescCoordinator }

func (c *Coordinator) Fields() ([]any, error) {
	return trimFields([]any{symbolsOrNil(c.Capabilities)}), nil
}

func (c *Coordinator) UnmarshalAMQP(list List) error {
	var err error
	c.Capabilities, err = fSymbolArray(list, 0, "coordinator.capabilities")
	return err
}
