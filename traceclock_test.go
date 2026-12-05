package traceclock

import (
	"strings"
	"testing"
	"time"
)

var testBase = time.Date(2026, 12, 6, 0, 0, 0, 0, time.UTC)

func at(milliseconds int64) time.Time {
	return testBase.Add(time.Duration(milliseconds) * time.Millisecond)
}

func shifted(timestamp time.Time, milliseconds int64) time.Time {
	return timestamp.Add(time.Duration(milliseconds) * time.Millisecond)
}

func durationMilliseconds(start, end time.Time) int64 {
	return end.Sub(start).Milliseconds()
}

func hasAnomaly(result Result, kind AnomalyKind) bool {
	for _, anomaly := range result.Anomalies {
		if anomaly.Kind == kind {
			return true
		}
	}
	return false
}

func requireCorrection(t *testing.T, result Result, spanID string) SpanCorrection {
	t.Helper()
	correction, exists := result.CorrectionFor(spanID)
	if !exists {
		t.Fatalf("missing correction for span %q", spanID)
	}
	return correction
}

func assertInterval(t *testing.T, correction SpanCorrection, start, end int64) {
	t.Helper()
	if got := correction.CorrectedStart.Sub(testBase).Milliseconds(); got != start {
		t.Errorf("span %s corrected start = %dms, want %dms", correction.SpanID, got, start)
	}
	if got := correction.CorrectedEnd.Sub(testBase).Milliseconds(); got != end {
		t.Errorf("span %s corrected end = %dms, want %dms", correction.SpanID, got, end)
	}
}

func TestMultiHopPositiveAndNegativeSkewIsRestored(t *testing.T) {
	spans := []Span{
		{
			TraceID: "trace", SpanID: "a", Host: "host-a", Kind: SpanKindClient,
			Start: at(100), End: at(170),
		},
		{
			TraceID: "trace", SpanID: "b", ParentID: "a", Host: "host-b", Kind: SpanKindServer,
			Start: shifted(at(120), 80), End: shifted(at(150), 80),
		},
		{
			TraceID: "trace", SpanID: "c", ParentID: "b", Host: "host-c",
			Start: shifted(at(125), -40), End: shifted(at(145), -40),
		},
	}

	result := CorrectTrace(Trace{ID: "trace", Spans: spans})
	if result.HasClockJump() {
		t.Fatalf("unexpected clock jump: %+v", result.ClockJumps)
	}
	if got := result.HostOffsets["host-a"]; got != 0 {
		t.Errorf("host-a offset = %s, want 0", got)
	}
	if got := result.HostOffsets["host-b"]; got != -80*time.Millisecond {
		t.Errorf("host-b offset = %s, want -80ms", got)
	}
	if got := result.HostOffsets["host-c"]; got != 40*time.Millisecond {
		t.Errorf("host-c offset = %s, want +40ms", got)
	}

	assertInterval(t, requireCorrection(t, result, "a"), 100, 170)
	assertInterval(t, requireCorrection(t, result, "b"), 120, 150)
	assertInterval(t, requireCorrection(t, result, "c"), 125, 145)
	for _, spanID := range []string{"a", "b", "c"} {
		correction := requireCorrection(t, result, spanID)
		if correction.CausalityStartOffset != 0 || correction.CausalityEndOffset != 0 {
			t.Errorf("span %s needed residual causality repair: %+v", spanID, correction)
		}
	}
}

func TestRepeatedCallsToSameHostShareOneConsistentOffset(t *testing.T) {
	spans := []Span{
		{TraceID: "trace", SpanID: "call-1", Host: "host-a", Kind: SpanKindClient, Start: at(100), End: at(170)},
		{TraceID: "trace", SpanID: "server-1", ParentID: "call-1", Host: "host-b", Kind: SpanKindServer,
			Start: shifted(at(120), 50), End: shifted(at(150), 50)},
		{TraceID: "trace", SpanID: "call-2", Host: "host-a", Kind: SpanKindClient, Start: at(300), End: at(370)},
		{TraceID: "trace", SpanID: "server-2", ParentID: "call-2", Host: "host-b", Kind: SpanKindServer,
			Start: shifted(at(320), 50), End: shifted(at(350), 50)},
	}

	result := CorrectTrace(Trace{ID: "trace", Spans: spans})
	if result.HasClockJump() {
		t.Fatalf("consistent repeated calls must not report a clock jump: %+v", result.ClockJumps)
	}
	if got := result.HostOffsets["host-b"]; got != -50*time.Millisecond {
		t.Errorf("host-b offset = %s, want -50ms", got)
	}
	for _, spanID := range []string{"server-1", "server-2"} {
		correction := requireCorrection(t, result, spanID)
		if correction.ClockOffset != -50*time.Millisecond {
			t.Errorf("%s clock offset = %s, want -50ms", spanID, correction.ClockOffset)
		}
	}
	assertInterval(t, requireCorrection(t, result, "server-1"), 120, 150)
	assertInterval(t, requireCorrection(t, result, "server-2"), 320, 350)
}

func TestContradictoryRepeatedCallsUseLeastSquaresAndFlagClockJump(t *testing.T) {
	spans := []Span{
		{TraceID: "trace", SpanID: "call-1", Host: "host-a", Start: at(100), End: at(170)},
		{TraceID: "trace", SpanID: "server-1", ParentID: "call-1", Host: "host-b",
			Start: shifted(at(120), 50), End: shifted(at(150), 50)},
		{TraceID: "trace", SpanID: "call-2", Host: "host-a", Start: at(300), End: at(370)},
		{TraceID: "trace", SpanID: "server-2", ParentID: "call-2", Host: "host-b",
			Start: shifted(at(320), 100), End: shifted(at(350), 100)},
	}

	result := CorrectTrace(Trace{ID: "trace", Spans: spans})
	if !result.HasClockJump() {
		t.Fatalf("expected a clock jump for disjoint host-pair intervals")
	}
	jump := result.ClockJumps[0]
	if len(jump.Hosts) != 2 || jump.Hosts[0] != "host-a" || jump.Hosts[1] != "host-b" {
		t.Errorf("clock jump hosts = %v, want [host-a host-b]", jump.Hosts)
	}
	if jump.EstimatedOffset != -75*time.Millisecond {
		t.Errorf("least-squares repeated-call offset = %s, want -75ms", jump.EstimatedOffset)
	}
	if got := result.HostOffsets["host-b"]; got != -75*time.Millisecond {
		t.Errorf("host-b offset = %s, want least-squares -75ms", got)
	}
	if !hasAnomaly(result, AnomalyClockJump) {
		t.Errorf("clock jump was not present in anomalies")
	}
}

func TestFollowsFromIsNotEndClipped(t *testing.T) {
	spans := []Span{
		{TraceID: "trace", SpanID: "parent", Host: "host-a", Start: at(100), End: at(150)},
		{
			TraceID: "trace", SpanID: "async", Host: "host-b",
			References: []Reference{{Type: FollowsFrom, ParentID: "parent"}},
			Start:      shifted(at(200), 20), End: shifted(at(300), 20),
		},
	}

	result := CorrectTrace(Trace{ID: "trace", Spans: spans})
	if hasAnomaly(result, AnomalyCausalityRepair) {
		t.Errorf("FollowsFrom must not be causally repaired when it already starts after its parent: %+v", result.Anomalies)
	}
	async := requireCorrection(t, result, "async")
	if async.CorrectedStart.Before(result.Corrections[0].CorrectedStart) {
		t.Errorf("FollowsFrom child starts before parent")
	}
	if !async.CorrectedEnd.After(requireCorrection(t, result, "parent").CorrectedEnd) {
		t.Errorf("FollowsFrom child end was incorrectly truncated to the parent end")
	}
	if durationMilliseconds(async.OriginalStart, async.OriginalEnd) != durationMilliseconds(async.CorrectedStart, async.CorrectedEnd) {
		t.Errorf("FollowsFrom child duration changed")
	}
}

func TestCyclesOrphansAndSelfReferencesAreTolerated(t *testing.T) {
	spans := []Span{
		{TraceID: "trace", SpanID: "a", ParentID: "b", Host: "host-a", Start: at(100), End: at(150)},
		{TraceID: "trace", SpanID: "b", ParentID: "a", Host: "host-b", Start: at(120), End: at(140)},
		{TraceID: "trace", SpanID: "orphan-fragment", ParentID: "missing", Host: "host-c", Start: at(200), End: at(300)},
		{TraceID: "trace", SpanID: "self", ParentID: "self", Host: "host-d", Start: at(400), End: at(450)},
	}

	graph, graphAnomalies := BuildCausalGraph(spans)
	if len(graph.Nodes) != 4 {
		t.Fatalf("graph nodes = %d, want 4", len(graph.Nodes))
	}
	if len(graph.Edges) != 1 {
		t.Errorf("accepted DAG edges = %d, want 1 after cycle break", len(graph.Edges))
	}
	if !hasAnomaly(Result{Anomalies: graphAnomalies}, AnomalyCycle) {
		t.Errorf("cycle anomaly missing")
	}
	if !hasAnomaly(Result{Anomalies: graphAnomalies}, AnomalyOrphanSpan) {
		t.Errorf("orphan anomaly missing")
	}
	if !hasAnomaly(Result{Anomalies: graphAnomalies}, AnomalySelfReference) {
		t.Errorf("self-reference anomaly missing")
	}

	result := CorrectTrace(Trace{ID: "trace", Spans: spans})
	ids := make(map[string]bool)
	for _, correction := range result.Corrections {
		ids[correction.SpanID] = true
	}
	for _, spanID := range []string{"a", "b", "orphan-fragment", "self"} {
		if !ids[spanID] {
			t.Errorf("correction missing for %q after structural faults", spanID)
		}
	}
	for _, edge := range result.Graph.Edges {
		parent := requireCorrection(t, result, edge.ParentSpanID)
		child := requireCorrection(t, result, edge.ChildSpanID)
		if child.CorrectedStart.Before(parent.CorrectedStart) || child.CorrectedEnd.After(parent.CorrectedEnd) {
			t.Errorf("accepted ChildOf edge %s -> %s is not nested after repair", edge.ParentSpanID, edge.ChildSpanID)
		}
	}
	if hasAnomaly(result, AnomalyResidualCausality) {
		t.Errorf("unexpected residual causality violation: %+v", result.Anomalies)
	}
}

func TestSharedSpanRPCModelIsDistinguished(t *testing.T) {
	spans := []Span{
		{TraceID: "trace", SpanID: "shared", Host: "host-a", Start: at(100), End: at(170)},
	}
	rpcs := []RPCExchange{{
		ClientSpanID: "shared",
		ServerSpanID: "shared",
		ClientHost:   "host-a",
		ServerHost:   "host-b",
		CS:           at(100),
		CR:           at(170),
		SR:           at(170),
		SS:           at(200),
	}}

	result := CorrectTrace(Trace{ID: "trace", Spans: spans, RPCs: rpcs})
	if len(result.Graph.Edges) != 0 {
		t.Errorf("shared-span RPC must not create a parent-child edge")
	}
	if len(result.RPCs) != 1 || !result.RPCs[0].SameSpan {
		t.Fatalf("expected one shared-span RPC result, got %+v", result.RPCs)
	}
	if got := result.HostOffsets["host-b"]; got != -50*time.Millisecond {
		t.Errorf("host-b offset = %s, want -50ms", got)
	}
	if hasAnomaly(result, AnomalyDuplicateSpanID) {
		t.Errorf("shared-span model must not be reported as a duplicate span")
	}
}

func TestSameHostExplicitRPCDoesNotInventSkew(t *testing.T) {
	spans := []Span{
		{TraceID: "trace", SpanID: "client", Host: "host-a", Start: at(100), End: at(170)},
		{TraceID: "trace", SpanID: "server", ParentID: "client", Host: "host-a",
			Start: at(120), End: at(150)},
	}
	rpcs := []RPCExchange{{
		ClientSpanID: "client",
		ServerSpanID: "server",
		CS:           at(100),
		CR:           at(170),
		SR:           at(120),
		SS:           at(150),
	}}

	result := CorrectTrace(Trace{ID: "trace", Spans: spans, RPCs: rpcs})
	if result.HasClockJump() {
		t.Errorf("same-host RPC with a valid zero offset was flagged: %+v", result.ClockJumps)
	}
	if got := result.HostOffsets["host-a"]; got != 0 {
		t.Errorf("host-a offset = %s, want 0", got)
	}
	if len(result.RPCs) != 1 || !result.RPCs[0].CausalityOK {
		t.Errorf("same-host RPC should remain causally valid: %+v", result.RPCs)
	}
}

func TestExplicitRPCRepairsDoubleSpanModel(t *testing.T) {
	spans := []Span{
		{TraceID: "trace", SpanID: "client", Host: "host-a", Start: at(100), End: at(170)},
		{TraceID: "trace", SpanID: "server", ParentID: "client", Host: "host-b",
			Start: shifted(at(120), 30), End: shifted(at(150), 30)},
	}
	rpcs := []RPCExchange{{
		ClientSpanID: "client",
		ServerSpanID: "server",
		CS:           at(100),
		CR:           at(170),
		SR:           shifted(at(120), 30),
		SS:           shifted(at(150), 30),
	}}

	result := CorrectTrace(Trace{ID: "trace", Spans: spans, RPCs: rpcs})
	if got := result.HostOffsets["host-b"]; got != -30*time.Millisecond {
		t.Errorf("host-b offset = %s, want -30ms", got)
	}
	assertInterval(t, requireCorrection(t, result, "server"), 120, 150)
	if len(result.RPCs) != 1 || result.RPCs[0].Inferred {
		t.Errorf("explicit RPC was not used or was duplicated by inference: %+v", result.RPCs)
	}
	if !result.RPCs[0].CausalityOK {
		t.Errorf("corrected explicit RPC still violates its causal bounds")
	}
}

func TestTraceIDScopesReferences(t *testing.T) {
	spans := []Span{
		{TraceID: "trace-1", SpanID: "root", Host: "host-a", Start: at(100), End: at(170)},
		{TraceID: "trace-2", SpanID: "other-root", Host: "host-b", Start: at(200), End: at(220)},
		{TraceID: "trace-2", SpanID: "child", ParentID: "root", Host: "host-c", Start: at(210), End: at(215)},
	}

	result := CorrectTrace(Trace{Spans: spans})
	if !hasAnomaly(result, AnomalyOrphanSpan) {
		t.Errorf("a cross-trace parent reference must be an orphan")
	}
	for _, anomaly := range result.Anomalies {
		if anomaly.Kind == AnomalyOrphanSpan && !strings.Contains(anomaly.Detail, "trace-2") {
			t.Errorf("orphan detail does not identify the trace: %q", anomaly.Detail)
		}
	}
}

func TestBuildGraphIsDeterministic(t *testing.T) {
	spans := []Span{
		{TraceID: "trace", SpanID: "2", ParentID: "1", Host: "host-a", Start: at(1), End: at(2)},
		{TraceID: "trace", SpanID: "1", Host: "host-b", Start: at(0), End: at(3)},
	}
	first, _ := BuildGraph(spans)
	second, _ := BuildGraph(spans)
	if len(first.Edges) != 1 || len(second.Edges) != 1 {
		t.Fatalf("edge counts differ: %d vs %d", len(first.Edges), len(second.Edges))
	}
	if first.Edges[0] != second.Edges[0] {
		t.Errorf("graph edge order is not deterministic")
	}
}

func TestConvenienceWrappers(t *testing.T) {
	spans := []Span{
		{TraceID: "trace", SpanID: "root", Host: "host-a", Start: at(0), End: at(100)},
	}
	direct := CorrectSpans(spans)
	withOptions := CorrectWithOptions(spans, nil, Options{})
	if len(direct.Corrections) != 1 || len(withOptions.Corrections) != 1 {
		t.Fatalf("convenience wrappers returned %d and %d corrections", len(direct.Corrections), len(withOptions.Corrections))
	}
}
