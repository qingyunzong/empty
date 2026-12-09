package drda

// ChainState is the observable state of a directional DSS chain.
type ChainState struct {
	// Frames is the number of headers observed.
	Frames int

	// Open is true when the most recent frame had Chained set and therefore
	// announced another DSS.
	Open bool

	// SameCorrelationHint is true when the previous header asked the next DSS
	// to reuse its correlation identifier.
	SameCorrelationHint bool

	// ExpectedCorrelation is the identifier required by that hint.
	ExpectedCorrelation uint16

	// LastCorrelation is the correlation ID of the most recent frame.
	LastCorrelation uint16

	// LastOffset is the absolute stream offset of the most recent frame.
	LastOffset int
}

// ChainTracker enforces the stateful DSS chaining and correlation rules. It is
// not safe for concurrent use by itself; StreamParser synchronizes its own
// tracker.
type ChainTracker struct {
	cfg      Config
	state    ChainState
	finished bool
}

// NewChainTracker creates a chain state machine using the supplied configuration.
func NewChainTracker(cfg Config) *ChainTracker {
	return &ChainTracker{cfg: cfg.normalized()}
}

// State returns a copy of the current chain state.
func (t *ChainTracker) State() ChainState {
	if t == nil {
		return ChainState{}
	}
	return t.state
}

// Reset clears all chain state.
func (t *ChainTracker) Reset() {
	if t == nil {
		return
	}
	t.state = ChainState{}
	t.finished = false
}

// Observe validates one frame against the preceding chain state and updates
// the state machine.
func (t *ChainTracker) Observe(frame *Frame) error {
	if t == nil {
		return protocolError(CodeUnsupportedFormat, 0, "nil chain tracker")
	}
	if frame == nil {
		return protocolError(CodeDSSLengthMismatch, 0, "nil DSS frame")
	}

	t.state.Frames++
	offset := frame.Offset
	flags := frame.Flags

	if flags.SameCorrelation() && !flags.Chained() {
		return protocolError(CodeChainSameCorrelationWithoutChain, offset+3,
			"DSSFMT bit Same Correlation requires the Chained bit")
	}
	if flags.Continue() && !flags.Chained() {
		return protocolError(CodeChainContinueWithoutChain, offset+3,
			"Continue/error-continuation requires the Chained bit")
	}
	if flags.Continue() && !t.state.Open {
		return protocolError(CodeContinuationNotFound, offset+3,
			"Continue DSS has no open preceding chain")
	}

	if t.state.SameCorrelationHint && frame.CorrelationID != t.state.ExpectedCorrelation {
		err := protocolError(CodeCorrelationMismatchAfterHint, offset+4,
			"expected correlation 0x"+uint16Hex(t.state.ExpectedCorrelation)+
				", got 0x"+uint16Hex(frame.CorrelationID))
		t.state.SameCorrelationHint = false
		return err
	}
	t.state.SameCorrelationHint = false

	t.state.LastCorrelation = frame.CorrelationID
	t.state.LastOffset = offset
	t.state.Open = flags.Chained()

	if flags.SameCorrelation() && flags.Chained() {
		t.state.SameCorrelationHint = true
		t.state.ExpectedCorrelation = frame.CorrelationID
	}

	return nil
}

// Finish verifies that a chain announced by the final Chained frame has ended.
func (t *ChainTracker) Finish() error {
	if t == nil || t.finished {
		return nil
	}
	t.finished = true
	if t.state.Open {
		return protocolError(CodeChainingWithoutNextDSS, t.state.LastOffset,
			"stream ended after a DSS with Chained set")
	}
	return nil
}

// ValidateChain validates a complete ordered frame slice.
func ValidateChain(frames []*Frame, options ...Option) error {
	tracker := NewChainTracker(configFromOptions(options))
	for _, frame := range frames {
		if err := tracker.Observe(frame); err != nil {
			return err
		}
	}
	return tracker.Finish()
}

func uint16Hex(value uint16) string {
	const digits = "0123456789ABCDEF"
	out := make([]byte, 4)
	out[0] = digits[(value>>12)&0x0F]
	out[1] = digits[(value>>8)&0x0F]
	out[2] = digits[(value>>4)&0x0F]
	out[3] = digits[value&0x0F]
	return string(out)
}
