package traceclock

import (
	"fmt"
	"sort"
	"time"
)

func correctTrace(trace Trace, options Options) Result {
	state := buildStateFromTrace(trace)
	observations, rpcAnomalies, rpcJumps := collectRPCObservations(state, options)
	pairs, pairJumps, pairAnomalies := aggregateHostPairs(observations, options.ClockJumpTolerance)
	offsets, solverJumps, solverAnomalies := solveHostOffsets(state, pairs, options)

	anomalies := append([]Anomaly(nil), state.anomalies...)
	anomalies = append(anomalies, rpcAnomalies...)
	anomalies = append(anomalies, pairAnomalies...)
	anomalies = append(anomalies, solverAnomalies...)
	anomalies = dedupeAnomalies(anomalies)

	jumps := append([]ClockJump(nil), rpcJumps...)
	jumps = append(jumps, pairJumps...)
	jumps = append(jumps, solverJumps...)

	correctedStarts := make([]time.Time, len(state.nodes))
	correctedEnds := make([]time.Time, len(state.nodes))
	for i := range state.nodes {
		offset := offsets[state.nodes[i].hostKey]
		correctedStarts[i] = state.nodes[i].span.Start.Add(offset)
		correctedEnds[i] = state.nodes[i].span.End.Add(offset)
	}

	var repairAnomalies []Anomaly
	if !options.DisableCausalityRepair {
		repairAnomalies = applyCausalityRepairs(state, correctedStarts, correctedEnds)
		anomalies = append(anomalies, repairAnomalies...)
		anomalies = dedupeAnomalies(anomalies)
	}

	residualAnomalies := verifyCausality(state, correctedStarts, correctedEnds)
	anomalies = append(anomalies, residualAnomalies...)
	anomalies = dedupeAnomalies(anomalies)

	corrections := make([]SpanCorrection, 0, len(state.nodes))
	for i := range state.nodes {
		node := &state.nodes[i]
		offset := offsets[node.hostKey]
		clockStart := node.span.Start.Add(offset)
		clockEnd := node.span.End.Add(offset)
		startDelta := correctedStarts[i].Sub(clockStart)
		endDelta := correctedEnds[i].Sub(clockEnd)
		corrections = append(corrections, SpanCorrection{
			TraceID:              node.span.TraceID,
			SpanID:               node.span.SpanID,
			OperationName:        node.span.OperationName,
			ServiceName:          node.span.ServiceName,
			Host:                 node.span.Host,
			OriginalStart:        node.span.Start,
			OriginalEnd:          node.span.End,
			CorrectedStart:       correctedStarts[i],
			CorrectedEnd:         correctedEnds[i],
			ClockOffset:          offset,
			CausalityStartOffset: startDelta,
			CausalityEndOffset:   endDelta,
			TotalStartOffset:     correctedStarts[i].Sub(node.span.Start),
			TotalEndOffset:       correctedEnds[i].Sub(node.span.End),
			Adjusted:             correctedStarts[i].Sub(node.span.Start) != 0 || correctedEnds[i].Sub(node.span.End) != 0,
		})
	}

	hostOffsets := make(map[string]time.Duration)
	for hostKey, offset := range offsets {
		if host := displayHost(hostKey); host != "" {
			hostOffsets[host] = offset
		}
	}

	rpcResults := buildRPCResults(observations, offsets, options.ClockJumpTolerance)
	return Result{
		Corrections: corrections,
		HostOffsets: hostOffsets,
		Graph:       state.publicGraph(),
		RPCs:        rpcResults,
		Anomalies:   anomalies,
		ClockJumps:  jumps,
	}
}

func applyCausalityRepairs(state *buildState, starts, ends []time.Time) []Anomaly {
	order := state.topologicalOrder()
	var anomalies []Anomaly

	for _, parent := range order {
		for _, child := range state.children[parent] {
			relation := relationForEdge(state, parent, child)
			if relation == "" {
				continue
			}
			parentStart, parentEnd := starts[parent], ends[parent]
			childStart, childEnd := starts[child], ends[child]
			if parentEnd.Before(parentStart) || childEnd.Before(childStart) {
				continue
			}

			switch relation {
			case ChildOf:
				newStart, newEnd, adjustStart, adjustEnd := fitChildInsideParent(
					parentStart, parentEnd, childStart, childEnd,
				)
				if adjustStart != 0 || adjustEnd != 0 {
					starts[child], ends[child] = newStart, newEnd
					anomalies = append(anomalies, Anomaly{
						Kind:    AnomalyCausalityRepair,
						SpanIDs: []string{state.nodes[parent].span.SpanID, state.nodes[child].span.SpanID},
						Hosts:   nonEmptyHosts(state.nodes[parent].span.Host, state.nodes[child].span.Host),
						Detail: fmt.Sprintf(
							"ChildOf child %q adjusted by start=%s end=%s to fit parent %q",
							state.nodes[child].span.SpanID, adjustStart, adjustEnd, state.nodes[parent].span.SpanID,
						),
					})
				}
			case FollowsFrom:
				if childStart.Before(parentStart) {
					shift := parentStart.Sub(childStart)
					starts[child] = childStart.Add(shift)
					ends[child] = childEnd.Add(shift)
					anomalies = append(anomalies, Anomaly{
						Kind:    AnomalyCausalityRepair,
						SpanIDs: []string{state.nodes[parent].span.SpanID, state.nodes[child].span.SpanID},
						Hosts:   nonEmptyHosts(state.nodes[parent].span.Host, state.nodes[child].span.Host),
						Detail: fmt.Sprintf(
							"FollowsFrom child %q shifted by %s to start after parent %q",
							state.nodes[child].span.SpanID, shift, state.nodes[parent].span.SpanID,
						),
					})
				}
			}
		}
	}
	return anomalies
}

func fitChildInsideParent(parentStart, parentEnd, childStart, childEnd time.Time) (time.Time, time.Time, time.Duration, time.Duration) {
	childDuration := childEnd.Sub(childStart)
	parentDuration := parentEnd.Sub(parentStart)
	if childDuration <= parentDuration {
		lowerShift := parentStart.Sub(childStart)
		upperShift := parentEnd.Sub(childEnd)
		var shift time.Duration
		switch {
		case lowerShift > 0:
			shift = lowerShift
		case upperShift < 0:
			shift = upperShift
		default:
			shift = 0
		}
		if shift != 0 {
			return childStart.Add(shift), childEnd.Add(shift), shift, shift
		}
		return childStart, childEnd, 0, 0
	}

	newStart, newEnd := childStart, childEnd
	if newStart.Before(parentStart) {
		newStart = parentStart
	}
	if newEnd.After(parentEnd) {
		newEnd = parentEnd
	}
	if newEnd.Before(newStart) {
		newStart, newEnd = parentStart, parentEnd
	}
	return newStart, newEnd, newStart.Sub(childStart), newEnd.Sub(childEnd)
}

func verifyCausality(state *buildState, starts, ends []time.Time) []Anomaly {
	var anomalies []Anomaly
	for _, edge := range state.edges {
		switch edge.relation {
		case ChildOf:
			if starts[edge.child].Before(starts[edge.parent]) || ends[edge.child].After(ends[edge.parent]) {
				anomalies = append(anomalies, Anomaly{
					Kind:    AnomalyResidualCausality,
					SpanIDs: []string{state.nodes[edge.parent].span.SpanID, state.nodes[edge.child].span.SpanID},
					Hosts:   nonEmptyHosts(state.nodes[edge.parent].span.Host, state.nodes[edge.child].span.Host),
					Detail:  "ChildOf span is still outside its parent interval",
				})
			}
		case FollowsFrom:
			if starts[edge.child].Before(starts[edge.parent]) {
				anomalies = append(anomalies, Anomaly{
					Kind:    AnomalyResidualCausality,
					SpanIDs: []string{state.nodes[edge.parent].span.SpanID, state.nodes[edge.child].span.SpanID},
					Hosts:   nonEmptyHosts(state.nodes[edge.parent].span.Host, state.nodes[edge.child].span.Host),
					Detail:  "FollowsFrom span still starts before its parent starts",
				})
			}
		}
	}
	return anomalies
}

func relationForEdge(state *buildState, parent, child int) RelationType {
	for _, edge := range state.edges {
		if edge.parent == parent && edge.child == child {
			return edge.relation
		}
	}
	return ""
}

func dedupeAnomalies(anomalies []Anomaly) []Anomaly {
	if len(anomalies) == 0 {
		return nil
	}
	type key struct {
		kind   AnomalyKind
		spans  string
		hosts  string
		detail string
	}
	seen := make(map[key]struct{}, len(anomalies))
	result := make([]Anomaly, 0, len(anomalies))
	for _, anomaly := range anomalies {
		spanIDs := sortedStrings(anomaly.SpanIDs)
		hosts := sortedStrings(anomaly.Hosts)
		key := key{
			kind:   anomaly.Kind,
			spans:  stringListKey(spanIDs),
			hosts:  stringListKey(hosts),
			detail: anomaly.Detail,
		}
		if _, exists := seen[key]; exists {
			continue
		}
		seen[key] = struct{}{}
		anomaly.SpanIDs = spanIDs
		anomaly.Hosts = hosts
		result = append(result, anomaly)
	}
	sort.SliceStable(result, func(i, j int) bool {
		if result[i].Kind != result[j].Kind {
			return result[i].Kind < result[j].Kind
		}
		return stringListKey(result[i].SpanIDs) < stringListKey(result[j].SpanIDs)
	})
	return result
}

func stringListKey(values []string) string {
	result := ""
	for _, value := range values {
		result += value + "\x00"
	}
	return result
}
