package traceclock

import (
	"fmt"
	"strings"
	"time"
)

// RelationType is the causal relationship between a span and its parent.
type RelationType string

const (
	// ChildOf is a strict synchronous relationship. The complete child
	// interval must be contained in the parent interval.
	ChildOf RelationType = "CHILD_OF"

	// FollowsFrom is an asynchronous relationship. The child only has to
	// start after the parent has started; it may finish after the parent.
	FollowsFrom RelationType = "FOLLOWS_FROM"
)

// SpanKind describes the role of a span. It is optional, but supplying
// client/server kinds makes the intent of RPC edges explicit.
type SpanKind string

const (
	SpanKindUnspecified SpanKind = ""
	SpanKindClient      SpanKind = "client"
	SpanKindServer      SpanKind = "server"
	SpanKindProducer    SpanKind = "producer"
	SpanKindConsumer    SpanKind = "consumer"
	SpanKindInternal    SpanKind = "internal"
)

// Reference is a causal parent reference. ParentID is resolved within the
// same trace. Type defaults to ChildOf when empty.
type Reference struct {
	Type     RelationType
	ParentID string
}

// Span is the subset of a Jaeger/Zipkin span needed for clock correction.
//
// Start and End are timestamps from the span's local host clock. SpanID must
// be unique inside a trace. ParentID is a convenience equivalent to a single
// ChildOf reference; References is used when a span has more than one causal
// parent. If References is non-empty, ParentID is not added a second time.
//
// Host identifies the host clock that produced Start and End. An empty host
// is handled as an isolated, unknown clock rather than accidentally combining
// unrelated spans.
type Span struct {
	TraceID       string
	SpanID        string
	ParentID      string
	OperationName string
	ServiceName   string
	Host          string
	Kind          SpanKind
	Start         time.Time
	End           time.Time
	References    []Reference
}

// RPCExchange contains the four canonical timestamps of a synchronous RPC.
//
//	CS: client sends request
//	CR: client receives response
//	SR: server receives request
//	SS: server sends response
//
// CS and CR are read from the client host clock; SR and SS are read from the
// server host clock. ClientSpanID and ServerSpanID may be equal. That form
// represents the shared/same-span RPC model and is deliberately not treated
// as a duplicate span or as a parent-child graph edge.
type RPCExchange struct {
	ClientSpanID string
	ServerSpanID string
	ClientHost   string
	ServerHost   string
	CS           time.Time
	CR           time.Time
	SR           time.Time
	SS           time.Time
}

// OffsetBounds returns the physically admissible correction of the server
// clock relative to the client clock:
//
//	lower <= serverOffset-clientOffset <= upper
func (e RPCExchange) OffsetBounds() (lower, upper time.Duration) {
	return e.CS.Sub(e.SR), e.CR.Sub(e.SS)
}

// OffsetMidpoint returns the symmetric-network-delay estimate of the server
// clock correction relative to the client clock.
func (e RPCExchange) OffsetMidpoint() time.Duration {
	return ((e.CS.Sub(e.SR)) + (e.CR.Sub(e.SS))) / 2
}

// Options controls correction behavior. Its zero value is valid and selects
// the defaults described on each field.
type Options struct {
	// DisableRPCInference prevents the engine from deriving RPC observations
	// from cross-host synchronous ChildOf edges. Explicit RPCExchange values
	// are still used. The default is false.
	DisableRPCInference bool

	// DisableCausalityRepair keeps timestamp corrections strictly to the
	// estimated per-host clock offsets. The default is false, which applies
	// minimal residual shifts/clips when inequalities still do not hold.
	DisableCausalityRepair bool

	// ClockJumpTolerance absorbs tiny interval disagreements caused by
	// timestamp rounding. Zero selects one nanosecond, which means any
	// observable contradiction is reported while still tolerating the
	// smallest representable Go timestamp difference.
	ClockJumpTolerance time.Duration
}

func (o Options) normalized() Options {
	if o.ClockJumpTolerance <= 0 {
		o.ClockJumpTolerance = time.Nanosecond
	}
	return o
}

// AnomalyKind classifies a structural or timing problem found in the trace.
type AnomalyKind string

const (
	AnomalyOrphanSpan          AnomalyKind = "orphan_span"
	AnomalyCycle               AnomalyKind = "cycle"
	AnomalySelfReference       AnomalyKind = "self_reference"
	AnomalyDuplicateSpanID     AnomalyKind = "duplicate_span_id"
	AnomalyInvalidReference    AnomalyKind = "invalid_reference"
	AnomalyInvalidSpanInterval AnomalyKind = "invalid_span_interval"
	AnomalyMissingHost         AnomalyKind = "missing_host"
	AnomalyInvalidRPC          AnomalyKind = "invalid_rpc"
	AnomalyClockJump           AnomalyKind = "clock_jump"
	AnomalyCausalityRepair     AnomalyKind = "causality_repair"
	AnomalyResidualCausality   AnomalyKind = "residual_causality_violation"
)

// Anomaly is a non-fatal finding. Correction continues whenever possible.
type Anomaly struct {
	Kind    AnomalyKind
	SpanIDs []string
	Hosts   []string
	Detail  string
}

// ClockJump records observations that cannot be explained by one constant
// clock offset for the listed host pair.
type ClockJump struct {
	Hosts           []string
	SpanIDs         []string
	LowerBound      time.Duration
	UpperBound      time.Duration
	EstimatedOffset time.Duration
	Detail          string
}

// CausalEdge is an accepted or ignored parent->child relationship.
type CausalEdge struct {
	ParentSpanID string
	ChildSpanID  string
	Relation     RelationType
}

// GraphNode is the graph-facing view of a span.
type GraphNode struct {
	TraceID       string
	SpanID        string
	ParentID      string
	OperationName string
	ServiceName   string
	Host          string
	Start         time.Time
	End           time.Time
	Orphan        bool
}

// CausalGraph is the tolerant DAG reconstructed from spans. IgnoredEdges
// contains self references, missing-parent edges, and edges removed to break
// a cycle.
type CausalGraph struct {
	Nodes        []GraphNode
	Roots        []string
	Edges        []CausalEdge
	IgnoredEdges []CausalEdge
}

// RPCResult describes one observation, whether explicit or inferred from a
// cross-host ChildOf edge.
type RPCResult struct {
	ClientSpanID string
	ServerSpanID string
	ClientHost   string
	ServerHost   string
	CS           time.Time
	CR           time.Time
	SR           time.Time
	SS           time.Time

	LowerBound   time.Duration
	UpperBound   time.Duration
	Midpoint     time.Duration
	ClientOffset time.Duration
	ServerOffset time.Duration
	CorrectedCS  time.Time
	CorrectedCR  time.Time
	CorrectedSR  time.Time
	CorrectedSS  time.Time
	SameSpan     bool
	Inferred     bool
	CausalityOK  bool
}

// SpanCorrection contains the complete timestamp audit trail for one span.
//
// ClockOffset is the host clock correction. CausalityStartOffset and
// CausalityEndOffset are additional adjustments made only to restore the
// ChildOf/FollowsFrom inequalities. TotalStartOffset and TotalEndOffset are
// the final corrected-minus-original values.
type SpanCorrection struct {
	TraceID       string
	SpanID        string
	OperationName string
	ServiceName   string
	Host          string

	OriginalStart  time.Time
	OriginalEnd    time.Time
	CorrectedStart time.Time
	CorrectedEnd   time.Time

	ClockOffset          time.Duration
	CausalityStartOffset time.Duration
	CausalityEndOffset   time.Duration
	TotalStartOffset     time.Duration
	TotalEndOffset       time.Duration
	Adjusted             bool
}

// Result is the output of CorrectTrace.
type Result struct {
	Corrections []SpanCorrection
	HostOffsets map[string]time.Duration
	Graph       CausalGraph
	RPCs        []RPCResult
	Anomalies   []Anomaly
	ClockJumps  []ClockJump
}

// CorrectionFor returns the audit record for a span ID.
func (r Result) CorrectionFor(spanID string) (SpanCorrection, bool) {
	for _, correction := range r.Corrections {
		if correction.SpanID == spanID {
			return correction, true
		}
	}
	return SpanCorrection{}, false
}

// HasClockJump reports whether any irreconcilable clock observation was found.
func (r Result) HasClockJump() bool {
	return len(r.ClockJumps) != 0
}

// CorrectTrace reconstructs the causal graph, estimates host offsets, and
// returns corrected timestamps plus a complete audit trail. An optional
// Options value may be supplied; the zero value selects defaults.
func CorrectTrace(trace Trace, options ...Options) Result {
	opts := Options{}
	if len(options) > 0 {
		opts = options[0]
	}
	return correctTrace(trace, opts.normalized())
}

// CorrectTraceWithOptions is the non-variadic form of CorrectTrace.
func CorrectTraceWithOptions(trace Trace, options Options) Result {
	return correctTrace(trace, options.normalized())
}

// Correct is a convenience wrapper for callers that do not need the Trace
// container.
func Correct(spans []Span, rpcs []RPCExchange) Result {
	return CorrectTrace(Trace{Spans: spans, RPCs: rpcs})
}

// CorrectSpans is a convenience wrapper for traces without explicit RPC
// exchanges.
func CorrectSpans(spans []Span) Result {
	return CorrectTrace(Trace{Spans: spans})
}

// CorrectWithOptions is the non-variadic convenience form of Correct.
func CorrectWithOptions(spans []Span, rpcs []RPCExchange, options Options) Result {
	return CorrectTraceWithOptions(Trace{Spans: spans, RPCs: rpcs}, options)
}

// Trace is a single distributed trace.
type Trace struct {
	ID    string
	Spans []Span
	RPCs  []RPCExchange
}

// BuildCausalGraph reconstructs the DAG without estimating clocks.
func BuildCausalGraph(spans []Span) (CausalGraph, []Anomaly) {
	state := buildStateFromSpans(spans)
	return state.publicGraph(), state.anomalies
}

// BuildGraph is an alias for BuildCausalGraph.
func BuildGraph(spans []Span) (CausalGraph, []Anomaly) {
	return BuildCausalGraph(spans)
}

func (e RPCExchange) validate() error {
	switch {
	case e.CS.IsZero() || e.CR.IsZero() || e.SR.IsZero() || e.SS.IsZero():
		return fmt.Errorf("one or more RPC timestamps are zero")
	case e.CR.Before(e.CS):
		return fmt.Errorf("client receive precedes client send")
	case e.SS.Before(e.SR):
		return fmt.Errorf("server send precedes server receive")
	case e.CR.Sub(e.CS) < e.SS.Sub(e.SR):
		return fmt.Errorf("client RPC interval is shorter than server processing interval")
	}
	return nil
}

func normalizeRelation(relation RelationType) (RelationType, bool) {
	normalized := strings.ToUpper(strings.TrimSpace(string(relation)))
	normalized = strings.ReplaceAll(normalized, "-", "_")
	switch RelationType(normalized) {
	case "", ChildOf:
		return ChildOf, true
	case FollowsFrom:
		return FollowsFrom, true
	default:
		return relation, false
	}
}
