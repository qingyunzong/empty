package traceclock

import (
	"fmt"
	"math"
	"sort"
	"strings"
	"time"
)

type rpcObservation struct {
	exchange   RPCExchange
	clientHost string
	serverHost string
	sameSpan   bool
	inferred   bool
	spanIDs    []string
}

type hostPairKey struct {
	low  string
	high string
}

type observedInterval struct {
	lower time.Duration
	upper time.Duration
	point time.Duration
	obs   *rpcObservation
}

type hostPair struct {
	low       string
	high      string
	intervals []observedInterval
	lower     time.Duration
	upper     time.Duration
	estimate  time.Duration
	conflict  bool
}

func collectRPCObservations(state *buildState, options Options) ([]*rpcObservation, []Anomaly, []ClockJump) {
	var observations []*rpcObservation
	var anomalies []Anomaly
	var jumps []ClockJump
	observedEdges := make(map[[2]string]struct{})
	spanByID := make(map[string]int, len(state.nodes))
	for index := range state.nodes {
		if _, exists := spanByID[state.nodes[index].span.SpanID]; !exists {
			spanByID[state.nodes[index].span.SpanID] = index
		}
	}

	if state == nil {
		return nil, nil, nil
	}
	for index, exchange := range state.rpcs {
		if err := exchange.validate(); err != nil {
			anomalies = append(anomalies, Anomaly{
				Kind:    AnomalyInvalidRPC,
				SpanIDs: nonEmptyStrings(exchange.ClientSpanID, exchange.ServerSpanID),
				Hosts:   nonEmptyHosts(exchange.ClientHost, exchange.ServerHost),
				Detail:  fmt.Sprintf("explicit RPC %d is invalid: %v", index, err),
			})
			continue
		}

		obs := &rpcObservation{
			exchange: exchange,
			sameSpan: exchange.ClientSpanID != "" && exchange.ClientSpanID == exchange.ServerSpanID,
			spanIDs:  nonEmptyStrings(exchange.ClientSpanID, exchange.ServerSpanID),
		}
		clientNode, serverNode := -1, -1
		if node, exists := spanByID[exchange.ClientSpanID]; exchange.ClientSpanID != "" && exists {
			clientNode = node
		}
		if node, exists := spanByID[exchange.ServerSpanID]; exchange.ServerSpanID != "" && exists {
			serverNode = node
		}

		obs.clientHost = explicitHostKey(exchange.ClientHost, state, clientNode)
		obs.serverHost = explicitHostKey(exchange.ServerHost, state, serverNode)
		if obs.clientHost == "" || obs.serverHost == "" {
			anomalies = append(anomalies, Anomaly{
				Kind:    AnomalyMissingHost,
				SpanIDs: obs.spanIDs,
				Hosts:   nonEmptyHosts(exchange.ClientHost, exchange.ServerHost),
				Detail:  "explicit RPC cannot be used for offset estimation because a host is missing",
			})
			continue
		}

		if exchange.ClientSpanID != "" && exchange.ServerSpanID != "" && exchange.ClientSpanID != exchange.ServerSpanID {
			observedEdges[[2]string{exchange.ClientSpanID, exchange.ServerSpanID}] = struct{}{}
		}
		observations = append(observations, obs)
	}

	if !options.DisableRPCInference {
		for _, edge := range state.edges {
			if edge.relation != ChildOf {
				continue
			}
			parent := &state.nodes[edge.parent]
			child := &state.nodes[edge.child]
			if parent.hostKey == child.hostKey {
				continue
			}
			if _, explicit := observedEdges[[2]string{parent.span.SpanID, child.span.SpanID}]; explicit {
				continue
			}
			inferred := RPCExchange{
				ClientSpanID: parent.span.SpanID,
				ServerSpanID: child.span.SpanID,
				CS:           parent.span.Start,
				CR:           parent.span.End,
				SR:           child.span.Start,
				SS:           child.span.End,
			}
			if err := inferred.validate(); err != nil {
				anomalies = append(anomalies, Anomaly{
					Kind:    AnomalyInvalidRPC,
					SpanIDs: []string{parent.span.SpanID, child.span.SpanID},
					Hosts:   nonEmptyHosts(parent.span.Host, child.span.Host),
					Detail:  fmt.Sprintf("inferred RPC for %q -> %q is invalid: %v", parent.span.SpanID, child.span.SpanID, err),
				})
				continue
			}
			observations = append(observations, &rpcObservation{
				exchange:   inferred,
				clientHost: parent.hostKey,
				serverHost: child.hostKey,
				inferred:   true,
				spanIDs:    []string{parent.span.SpanID, child.span.SpanID},
			})
		}
	}

	for _, obs := range observations {
		if obs.clientHost == obs.serverHost {
			lower, upper := obs.exchange.OffsetBounds()
			if !intervalContainsZero(lower, upper, options.ClockJumpTolerance) {
				host := displayHost(obs.clientHost)
				jumps = append(jumps, ClockJump{
					Hosts:           []string{host},
					SpanIDs:         sortedStrings(obs.spanIDs),
					LowerBound:      lower,
					UpperBound:      upper,
					EstimatedOffset: 0,
					Detail:          "same-host RPC observations violate a zero relative clock offset",
				})
				anomalies = append(anomalies, Anomaly{
					Kind:    AnomalyClockJump,
					SpanIDs: sortedStrings(obs.spanIDs),
					Hosts:   []string{host},
					Detail:  "same-host RPC observations imply a non-zero relative clock offset",
				})
			}
		}
	}

	return observations, anomalies, jumps
}

func explicitHostKey(explicit string, state *buildState, node int) string {
	if host := strings.TrimSpace(explicit); host != "" {
		return "host:" + host
	}
	if node >= 0 && node < len(state.nodes) && !strings.HasPrefix(state.nodes[node].hostKey, "unknown\x00") {
		return state.nodes[node].hostKey
	}
	return ""
}

func intervalContainsZero(lower, upper, tolerance time.Duration) bool {
	return lower <= tolerance && upper >= -tolerance
}

func aggregateHostPairs(observations []*rpcObservation, tolerance time.Duration) ([]*hostPair, []ClockJump, []Anomaly) {
	pairs := make(map[hostPairKey]*hostPair)
	for _, obs := range observations {
		if obs.clientHost == obs.serverHost {
			continue
		}
		low, high := obs.clientHost, obs.serverHost
		lower, upper := obs.exchange.OffsetBounds()
		if low > high {
			low, high = high, low
			lower, upper = -upper, -lower
		}
		key := hostPairKey{low: low, high: high}
		pair := pairs[key]
		if pair == nil {
			pair = &hostPair{
				low:   low,
				high:  high,
				lower: lower,
				upper: upper,
			}
			pairs[key] = pair
		}
		pair.intervals = append(pair.intervals, observedInterval{
			lower: lower,
			upper: upper,
			point: (lower + upper) / 2,
			obs:   obs,
		})
		if lower > pair.lower {
			pair.lower = lower
		}
		if upper < pair.upper {
			pair.upper = upper
		}
	}

	result := make([]*hostPair, 0, len(pairs))
	var jumps []ClockJump
	var anomalies []Anomaly
	for _, pair := range pairs {
		if pair.lower <= pair.upper {
			pair.estimate = midpoint(pair.lower, pair.upper)
		} else if pair.lower-pair.upper <= tolerance {
			pair.estimate = midpoint(pair.lower, pair.upper)
		} else {
			pair.conflict = true
			pair.estimate = meanPoint(pair.intervals)
			spanIDs := make([]string, 0)
			for _, interval := range pair.intervals {
				spanIDs = append(spanIDs, interval.obs.spanIDs...)
			}
			spanIDs = sortedStrings(spanIDs)
			hosts := []string{displayHost(pair.low), displayHost(pair.high)}
			jump := ClockJump{
				Hosts:           hosts,
				SpanIDs:         spanIDs,
				LowerBound:      pair.lower,
				UpperBound:      pair.upper,
				EstimatedOffset: pair.estimate,
				Detail:          "host-pair RPC intervals do not intersect; a clock jump is likely",
			}
			jumps = append(jumps, jump)
			anomalies = append(anomalies, Anomaly{
				Kind:    AnomalyClockJump,
				SpanIDs: spanIDs,
				Hosts:   hosts,
				Detail:  jump.Detail,
			})
		}
		result = append(result, pair)
	}
	sort.Slice(result, func(i, j int) bool {
		if result[i].low != result[j].low {
			return result[i].low < result[j].low
		}
		return result[i].high < result[j].high
	})
	return result, jumps, anomalies
}

func midpoint(lower, upper time.Duration) time.Duration {
	return lower/2 + upper/2 + (lower%2+upper%2)/2
}

func meanPoint(intervals []observedInterval) time.Duration {
	if len(intervals) == 0 {
		return 0
	}
	var sum float64
	for _, interval := range intervals {
		sum += float64(interval.point)
	}
	return time.Duration(math.Round(sum / float64(len(intervals))))
}

func solveHostOffsets(state *buildState, pairs []*hostPair, options Options) (map[string]time.Duration, []ClockJump, []Anomaly) {
	hosts := collectHosts(state, pairs)
	adjacency := make(map[string][]string, len(hosts))
	for _, pair := range pairs {
		adjacency[pair.low] = append(adjacency[pair.low], pair.high)
		adjacency[pair.high] = append(adjacency[pair.high], pair.low)
	}

	components := make([][]string, 0)
	visited := make(map[string]bool, len(hosts))
	for _, host := range hosts {
		if visited[host] {
			continue
		}
		component := make([]string, 0)
		stack := []string{host}
		visited[host] = true
		for len(stack) > 0 {
			current := stack[len(stack)-1]
			stack = stack[:len(stack)-1]
			component = append(component, current)
			for _, neighbor := range adjacency[current] {
				if !visited[neighbor] {
					visited[neighbor] = true
					stack = append(stack, neighbor)
				}
			}
		}
		sort.Strings(component)
		components = append(components, component)
	}

	rootHosts := rootHostOrder(state)
	offsets := make(map[string]time.Duration, len(hosts))
	var jumps []ClockJump
	var anomalies []Anomaly

	for _, component := range components {
		anchor := component[0]
		for _, root := range rootHosts {
			if hostInComponent(component, root) {
				anchor = root
				break
			}
		}

		componentPairs := pairsForComponent(pairs, component)
		solved, err := leastSquaresComponent(component, componentPairs, anchor)
		if err != nil {
			solved = spanningTreeFallback(component, componentPairs, anchor)
			anomalies = append(anomalies, Anomaly{
				Kind:   AnomalyInvalidRPC,
				Hosts:  componentDisplayHosts(component),
				Detail: fmt.Sprintf("global offset solver fell back to a spanning tree: %v", err),
			})
		}
		for i, host := range component {
			offsets[host] = solved[i]
		}

		if hasPairConflict(componentPairs) {
			continue
		}
		if hasInfeasibleDifferenceCycle(component, componentPairs, options.ClockJumpTolerance) {
			jumps = append(jumps, ClockJump{
				Hosts:           componentDisplayHosts(component),
				EstimatedOffset: 0,
				Detail:          "RPC interval constraints are infeasible around a host cycle",
			})
			anomalies = append(anomalies, Anomaly{
				Kind:   AnomalyClockJump,
				Hosts:  componentDisplayHosts(component),
				Detail: "RPC interval constraints are infeasible around a host cycle",
			})
		}
	}
	return offsets, jumps, anomalies
}

func collectHosts(state *buildState, pairs []*hostPair) []string {
	hostSet := make(map[string]struct{})
	for i := range state.nodes {
		hostSet[state.nodes[i].hostKey] = struct{}{}
	}
	for _, pair := range pairs {
		hostSet[pair.low] = struct{}{}
		hostSet[pair.high] = struct{}{}
	}
	hosts := make([]string, 0, len(hostSet))
	for host := range hostSet {
		hosts = append(hosts, host)
	}
	sort.Strings(hosts)
	return hosts
}

func rootHostOrder(state *buildState) []string {
	type rootCandidate struct {
		host  string
		start time.Time
		id    string
	}
	var roots []rootCandidate
	var orphanRoots []rootCandidate
	for i := range state.nodes {
		if len(state.parents[i]) != 0 {
			continue
		}
		host := state.nodes[i].hostKey
		if strings.HasPrefix(host, "unknown\x00") {
			continue
		}
		candidate := rootCandidate{
			host:  host,
			start: state.nodes[i].span.Start,
			id:    state.nodes[i].span.SpanID,
		}
		if state.nodes[i].orphan {
			orphanRoots = append(orphanRoots, candidate)
		} else {
			roots = append(roots, candidate)
		}
	}
	if len(roots) == 0 {
		roots = orphanRoots
	}
	sortRootCandidates := func(candidates []rootCandidate) {
		sort.SliceStable(candidates, func(i, j int) bool {
			if !candidates[i].start.Equal(candidates[j].start) {
				return candidates[i].start.Before(candidates[j].start)
			}
			if candidates[i].id != candidates[j].id {
				return candidates[i].id < candidates[j].id
			}
			return candidates[i].host < candidates[j].host
		})
	}
	sortRootCandidates(roots)
	order := make([]string, 0, len(roots))
	seen := make(map[string]struct{}, len(roots))
	for _, root := range roots {
		if _, exists := seen[root.host]; exists {
			continue
		}
		seen[root.host] = struct{}{}
		order = append(order, root.host)
	}
	return order
}

func hostInComponent(component []string, host string) bool {
	index := sort.SearchStrings(component, host)
	return index < len(component) && component[index] == host
}

func pairsForComponent(pairs []*hostPair, component []string) []*hostPair {
	result := make([]*hostPair, 0)
	for _, pair := range pairs {
		if hostInComponent(component, pair.low) && hostInComponent(component, pair.high) {
			result = append(result, pair)
		}
	}
	return result
}

func leastSquaresComponent(hosts []string, pairs []*hostPair, anchor string) ([]time.Duration, error) {
	n := len(hosts)
	if n == 0 {
		return nil, nil
	}
	index := make(map[string]int, n)
	for i, host := range hosts {
		index[host] = i
	}
	anchorIndex, exists := index[anchor]
	if !exists {
		anchorIndex = 0
	}
	if n == 1 {
		return []time.Duration{0}, nil
	}

	normal := make([][]float64, n)
	rhs := make([]float64, n)
	for i := range normal {
		normal[i] = make([]float64, n)
	}
	for _, pair := range pairs {
		low, high := index[pair.low], index[pair.high]
		estimate := float64(pair.estimate)
		normal[low][low]++
		normal[high][high]++
		normal[low][high]--
		normal[high][low]--
		rhs[low] -= estimate
		rhs[high] += estimate
	}

	for i := range normal[anchorIndex] {
		normal[anchorIndex][i] = 0
	}
	normal[anchorIndex][anchorIndex] = 1
	rhs[anchorIndex] = 0

	solution, err := gaussianSolve(normal, rhs)
	if err != nil {
		return nil, err
	}
	result := make([]time.Duration, n)
	for i, value := range solution {
		result[i] = time.Duration(math.Round(value))
	}
	return result, nil
}

func gaussianSolve(matrix [][]float64, rhs []float64) ([]float64, error) {
	n := len(rhs)
	for column := 0; column < n; column++ {
		pivot := column
		for row := column + 1; row < n; row++ {
			if math.Abs(matrix[row][column]) > math.Abs(matrix[pivot][column]) {
				pivot = row
			}
		}
		if math.Abs(matrix[pivot][column]) < 1e-12 {
			return nil, fmt.Errorf("singular normal equations at column %d", column)
		}
		if pivot != column {
			matrix[column], matrix[pivot] = matrix[pivot], matrix[column]
			rhs[column], rhs[pivot] = rhs[pivot], rhs[column]
		}
		pivotValue := matrix[column][column]
		for row := column + 1; row < n; row++ {
			factor := matrix[row][column] / pivotValue
			if factor == 0 {
				continue
			}
			for col := column; col < n; col++ {
				matrix[row][col] -= factor * matrix[column][col]
			}
			rhs[row] -= factor * rhs[column]
		}
	}

	solution := make([]float64, n)
	for row := n - 1; row >= 0; row-- {
		value := rhs[row]
		for col := row + 1; col < n; col++ {
			value -= matrix[row][col] * solution[col]
		}
		solution[row] = value / matrix[row][row]
	}
	return solution, nil
}

func spanningTreeFallback(hosts []string, pairs []*hostPair, anchor string) []time.Duration {
	offsets := make(map[string]time.Duration, len(hosts))
	visited := make(map[string]bool, len(hosts))
	adjacency := make(map[string][]*hostPair, len(hosts))
	for _, pair := range pairs {
		adjacency[pair.low] = append(adjacency[pair.low], pair)
		adjacency[pair.high] = append(adjacency[pair.high], pair)
	}
	stack := []string{anchor}
	visited[anchor] = true
	offsets[anchor] = 0
	for len(stack) > 0 {
		current := stack[len(stack)-1]
		stack = stack[:len(stack)-1]
		for _, pair := range adjacency[current] {
			var neighbor string
			var delta time.Duration
			if pair.low == current {
				neighbor = pair.high
				delta = pair.estimate
			} else {
				neighbor = pair.low
				delta = -pair.estimate
			}
			if visited[neighbor] {
				continue
			}
			visited[neighbor] = true
			offsets[neighbor] = offsets[current] + delta
			stack = append(stack, neighbor)
		}
	}
	result := make([]time.Duration, len(hosts))
	for i, host := range hosts {
		result[i] = offsets[host]
	}
	return result
}

func hasPairConflict(pairs []*hostPair) bool {
	for _, pair := range pairs {
		if pair.conflict {
			return true
		}
	}
	return false
}

func hasInfeasibleDifferenceCycle(hosts []string, pairs []*hostPair, tolerance time.Duration) bool {
	type constraint struct {
		from   int
		to     int
		weight float64
	}
	index := make(map[string]int, len(hosts))
	for i, host := range hosts {
		index[host] = i
	}
	constraints := make([]constraint, 0, len(pairs)*2)
	for _, pair := range pairs {
		low, high := index[pair.low], index[pair.high]
		constraints = append(constraints,
			constraint{from: low, to: high, weight: float64(pair.upper)},
			constraint{from: high, to: low, weight: -float64(pair.lower)},
		)
	}

	distances := make([]float64, len(hosts))
	epsilon := float64(tolerance) / 4
	for iteration := 0; iteration < len(hosts); iteration++ {
		changed := false
		for _, edge := range constraints {
			candidate := distances[edge.from] + edge.weight
			if candidate < distances[edge.to]-epsilon {
				distances[edge.to] = candidate
				changed = true
			}
		}
		if !changed {
			return false
		}
		if iteration == len(hosts)-1 {
			return true
		}
	}
	return false
}

func buildRPCResults(observations []*rpcObservation, offsets map[string]time.Duration, tolerance time.Duration) []RPCResult {
	results := make([]RPCResult, 0, len(observations))
	for _, obs := range observations {
		exchange := obs.exchange
		lower, upper := exchange.OffsetBounds()
		clientOffset := offsets[obs.clientHost]
		serverOffset := offsets[obs.serverHost]
		result := RPCResult{
			ClientSpanID: exchange.ClientSpanID,
			ServerSpanID: exchange.ServerSpanID,
			ClientHost:   displayHost(obs.clientHost),
			ServerHost:   displayHost(obs.serverHost),
			CS:           exchange.CS,
			CR:           exchange.CR,
			SR:           exchange.SR,
			SS:           exchange.SS,
			LowerBound:   lower,
			UpperBound:   upper,
			Midpoint:     exchange.OffsetMidpoint(),
			ClientOffset: clientOffset,
			ServerOffset: serverOffset,
			CorrectedCS:  exchange.CS.Add(clientOffset),
			CorrectedCR:  exchange.CR.Add(clientOffset),
			CorrectedSR:  exchange.SR.Add(serverOffset),
			CorrectedSS:  exchange.SS.Add(serverOffset),
			SameSpan:     obs.sameSpan,
			Inferred:     obs.inferred,
		}
		result.CausalityOK = !result.CorrectedCS.After(result.CorrectedSR.Add(tolerance)) &&
			!result.CorrectedSS.After(result.CorrectedCR.Add(tolerance))
		results = append(results, result)
	}
	return results
}

func displayHost(hostKey string) string {
	if strings.HasPrefix(hostKey, "host:") {
		return strings.TrimPrefix(hostKey, "host:")
	}
	return ""
}

func componentDisplayHosts(hosts []string) []string {
	result := make([]string, 0, len(hosts))
	for _, host := range hosts {
		if display := displayHost(host); display != "" {
			result = append(result, display)
		}
	}
	if len(result) == 0 {
		return nil
	}
	return result
}

func nonEmptyStrings(values ...string) []string {
	result := make([]string, 0, len(values))
	for _, value := range values {
		if strings.TrimSpace(value) != "" {
			result = append(result, value)
		}
	}
	return result
}

func sortedStrings(values []string) []string {
	if len(values) == 0 {
		return nil
	}
	result := append([]string(nil), values...)
	sort.Strings(result)
	deduped := result[:0]
	for _, value := range result {
		if len(deduped) == 0 || deduped[len(deduped)-1] != value {
			deduped = append(deduped, value)
		}
	}
	return deduped
}
