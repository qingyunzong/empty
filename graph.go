package traceclock

import (
	"fmt"
	"sort"
	"strings"
)

type internalEdge struct {
	parent   int
	child    int
	relation RelationType
}

type spanNode struct {
	span    Span
	hostKey string
	orphan  bool
}

type buildState struct {
	nodes     []spanNode
	byKey     map[string]int
	edges     []internalEdge
	ignored   []CausalEdge
	anomalies []Anomaly
	children  [][]int
	parents   [][]int
	rpcs      []RPCExchange
}

type edgeCandidate struct {
	parent   int
	child    int
	relation RelationType
}

func buildStateFromSpans(spans []Span) *buildState {
	state := &buildState{
		byKey: make(map[string]int, len(spans)),
	}

	for i, span := range spans {
		key := uniqueSpanKey(span, i)
		if _, exists := state.byKey[key]; exists {
			state.anomalies = append(state.anomalies, Anomaly{
				Kind:    AnomalyDuplicateSpanID,
				SpanIDs: []string{span.SpanID},
				Hosts:   nonEmptyHosts(span.Host),
				Detail:  fmt.Sprintf("duplicate span ID %q; first occurrence is used", span.SpanID),
			})
			continue
		}
		if span.SpanID == "" {
			state.anomalies = append(state.anomalies, Anomaly{
				Kind:   AnomalyInvalidReference,
				Hosts:  nonEmptyHosts(span.Host),
				Detail: fmt.Sprintf("span at input position %d has an empty span ID", i),
			})
		}
		if span.End.Before(span.Start) {
			state.anomalies = append(state.anomalies, Anomaly{
				Kind:    AnomalyInvalidSpanInterval,
				SpanIDs: []string{span.SpanID},
				Hosts:   nonEmptyHosts(span.Host),
				Detail:  "span end precedes span start",
			})
		}
		if strings.TrimSpace(span.Host) == "" {
			state.anomalies = append(state.anomalies, Anomaly{
				Kind:    AnomalyMissingHost,
				SpanIDs: []string{span.SpanID},
				Detail:  "span has no host; it will not share a clock offset with other spans",
			})
		}
		state.byKey[key] = len(state.nodes)
		state.nodes = append(state.nodes, spanNode{
			span:    span,
			hostKey: hostKeyForSpan(span, key),
		})
	}

	state.buildEdges()
	state.children = make([][]int, len(state.nodes))
	state.parents = make([][]int, len(state.nodes))
	for _, edge := range state.edges {
		state.children[edge.parent] = append(state.children[edge.parent], edge.child)
		state.parents[edge.child] = append(state.parents[edge.child], edge.parent)
	}
	return state
}

func buildStateFromTrace(trace Trace) *buildState {
	state := buildStateFromSpans(trace.Spans)
	state.rpcs = append([]RPCExchange(nil), trace.RPCs...)
	return state
}

func uniqueSpanKey(span Span, inputIndex int) string {
	if span.SpanID == "" {
		return fmt.Sprintf("%s\x00#%d", span.TraceID, inputIndex)
	}
	return span.TraceID + "\x00" + span.SpanID
}

func hostKeyForSpan(span Span, spanKey string) string {
	if host := strings.TrimSpace(span.Host); host != "" {
		return "host:" + host
	}
	return "unknown\x00" + spanKey
}

func nonEmptyHosts(hosts ...string) []string {
	result := make([]string, 0, len(hosts))
	for _, host := range hosts {
		if strings.TrimSpace(host) != "" {
			result = append(result, host)
		}
	}
	return result
}

func (state *buildState) buildEdges() {
	var candidates []edgeCandidate
	seen := make(map[string]struct{})
	ignored := make(map[string]struct{})

	ignore := func(edge CausalEdge, kind AnomalyKind, detail string, hosts []string) {
		key := edge.ParentSpanID + "\x00" + edge.ChildSpanID + "\x00" + string(edge.Relation)
		if _, exists := ignored[key]; !exists {
			state.ignored = append(state.ignored, edge)
			ignored[key] = struct{}{}
		}
		state.anomalies = append(state.anomalies, Anomaly{
			Kind:    kind,
			SpanIDs: []string{edge.ParentSpanID, edge.ChildSpanID},
			Hosts:   hosts,
			Detail:  detail,
		})
	}

	for childIndex := range state.nodes {
		child := &state.nodes[childIndex]
		references := child.span.References
		if len(references) == 0 && strings.TrimSpace(child.span.ParentID) != "" {
			references = []Reference{{Type: ChildOf, ParentID: child.span.ParentID}}
		}

		for refIndex, reference := range references {
			relation, valid := normalizeRelation(reference.Type)
			parentID := strings.TrimSpace(reference.ParentID)
			if !valid {
				ignore(CausalEdge{
					ParentSpanID: reference.ParentID,
					ChildSpanID:  child.span.SpanID,
					Relation:     reference.Type,
				}, AnomalyInvalidReference,
					fmt.Sprintf("unknown relation type %q on child %q reference %d", reference.Type, child.span.SpanID, refIndex),
					nonEmptyHosts(child.span.Host))
				continue
			}
			if parentID == "" {
				ignore(CausalEdge{
					ParentSpanID: "",
					ChildSpanID:  child.span.SpanID,
					Relation:     relation,
				}, AnomalyInvalidReference,
					fmt.Sprintf("child %q has an empty parent ID", child.span.SpanID),
					nonEmptyHosts(child.span.Host))
				continue
			}

			parentKey := child.span.TraceID + "\x00" + parentID
			parentIndex, exists := state.byKey[parentKey]
			if !exists {
				child.orphan = true
				ignore(CausalEdge{
					ParentSpanID: parentID,
					ChildSpanID:  child.span.SpanID,
					Relation:     relation,
				}, AnomalyOrphanSpan,
					fmt.Sprintf("parent %q of child %q is absent from trace %q", parentID, child.span.SpanID, child.span.TraceID),
					nonEmptyHosts(child.span.Host))
				continue
			}
			if parentIndex == childIndex {
				ignore(CausalEdge{
					ParentSpanID: parentID,
					ChildSpanID:  child.span.SpanID,
					Relation:     relation,
				}, AnomalySelfReference,
					fmt.Sprintf("span %q references itself as parent", child.span.SpanID),
					nonEmptyHosts(child.span.Host))
				continue
			}

			key := fmt.Sprintf("%d\x00%d\x00%s", parentIndex, childIndex, relation)
			if _, exists := seen[key]; exists {
				continue
			}
			seen[key] = struct{}{}
			candidates = append(candidates, edgeCandidate{
				parent:   parentIndex,
				child:    childIndex,
				relation: relation,
			})
		}
	}

	sort.SliceStable(candidates, func(i, j int) bool {
		left, right := candidates[i], candidates[j]
		if left.child != right.child {
			return state.nodes[left.child].span.SpanID < state.nodes[right.child].span.SpanID
		}
		if left.parent != right.parent {
			return state.nodes[left.parent].span.SpanID < state.nodes[right.parent].span.SpanID
		}
		return relationRank(left.relation) < relationRank(right.relation)
	})

	adjacency := make([][]int, len(state.nodes))
	for _, candidate := range candidates {
		if pathExists(adjacency, candidate.child, candidate.parent, len(state.nodes)) {
			edge := CausalEdge{
				ParentSpanID: state.nodes[candidate.parent].span.SpanID,
				ChildSpanID:  state.nodes[candidate.child].span.SpanID,
				Relation:     candidate.relation,
			}
			key := edge.ParentSpanID + "\x00" + edge.ChildSpanID + "\x00" + string(edge.Relation)
			if _, exists := ignored[key]; !exists {
				state.ignored = append(state.ignored, edge)
				ignored[key] = struct{}{}
			}
			state.anomalies = append(state.anomalies, Anomaly{
				Kind:    AnomalyCycle,
				SpanIDs: []string{edge.ParentSpanID, edge.ChildSpanID},
				Hosts:   nonEmptyHosts(state.nodes[candidate.parent].span.Host, state.nodes[candidate.child].span.Host),
				Detail:  fmt.Sprintf("edge %q -> %q would close a cycle and was ignored", edge.ParentSpanID, edge.ChildSpanID),
			})
			continue
		}
		state.edges = append(state.edges, internalEdge{
			parent:   candidate.parent,
			child:    candidate.child,
			relation: candidate.relation,
		})
		adjacency[candidate.parent] = append(adjacency[candidate.parent], candidate.child)
	}
}

func relationRank(relation RelationType) int {
	if relation == ChildOf {
		return 0
	}
	return 1
}

func pathExists(adjacency [][]int, from, to, nodeCount int) bool {
	if from == to {
		return true
	}
	visited := make([]bool, nodeCount)
	stack := []int{from}
	visited[from] = true
	for len(stack) > 0 {
		node := stack[len(stack)-1]
		stack = stack[:len(stack)-1]
		for _, next := range adjacency[node] {
			if next == to {
				return true
			}
			if !visited[next] {
				visited[next] = true
				stack = append(stack, next)
			}
		}
	}
	return false
}

func (state *buildState) topologicalOrder() []int {
	indegree := make([]int, len(state.nodes))
	for child := range state.nodes {
		indegree[child] = len(state.parents[child])
	}
	queue := make([]int, 0, len(state.nodes))
	for i := range state.nodes {
		if indegree[i] == 0 {
			queue = append(queue, i)
		}
	}
	sort.Ints(queue)

	order := make([]int, 0, len(state.nodes))
	for len(queue) > 0 {
		node := queue[0]
		queue = queue[1:]
		order = append(order, node)
		for _, child := range state.children[node] {
			indegree[child]--
			if indegree[child] == 0 {
				queue = append(queue, child)
			}
		}
	}

	if len(order) != len(state.nodes) {
		seen := make(map[int]struct{}, len(order))
		for _, node := range order {
			seen[node] = struct{}{}
		}
		for i := range state.nodes {
			if _, exists := seen[i]; !exists {
				order = append(order, i)
			}
		}
	}
	return order
}

func (state *buildState) publicGraph() CausalGraph {
	graph := CausalGraph{
		Nodes:        make([]GraphNode, 0, len(state.nodes)),
		Edges:        make([]CausalEdge, 0, len(state.edges)),
		IgnoredEdges: append([]CausalEdge(nil), state.ignored...),
	}
	for i := range state.nodes {
		node := &state.nodes[i]
		graph.Nodes = append(graph.Nodes, GraphNode{
			TraceID:       node.span.TraceID,
			SpanID:        node.span.SpanID,
			ParentID:      node.span.ParentID,
			OperationName: node.span.OperationName,
			ServiceName:   node.span.ServiceName,
			Host:          node.span.Host,
			Start:         node.span.Start,
			End:           node.span.End,
			Orphan:        node.orphan,
		})
		if len(state.parents[i]) == 0 {
			graph.Roots = append(graph.Roots, node.span.SpanID)
		}
	}
	for _, edge := range state.edges {
		graph.Edges = append(graph.Edges, CausalEdge{
			ParentSpanID: state.nodes[edge.parent].span.SpanID,
			ChildSpanID:  state.nodes[edge.child].span.SpanID,
			Relation:     edge.relation,
		})
	}
	sort.SliceStable(graph.IgnoredEdges, func(i, j int) bool {
		if graph.IgnoredEdges[i].ParentSpanID != graph.IgnoredEdges[j].ParentSpanID {
			return graph.IgnoredEdges[i].ParentSpanID < graph.IgnoredEdges[j].ParentSpanID
		}
		if graph.IgnoredEdges[i].ChildSpanID != graph.IgnoredEdges[j].ChildSpanID {
			return graph.IgnoredEdges[i].ChildSpanID < graph.IgnoredEdges[j].ChildSpanID
		}
		return relationRank(graph.IgnoredEdges[i].Relation) < relationRank(graph.IgnoredEdges[j].Relation)
	})
	sort.SliceStable(graph.Edges, func(i, j int) bool {
		if graph.Edges[i].ParentSpanID != graph.Edges[j].ParentSpanID {
			return graph.Edges[i].ParentSpanID < graph.Edges[j].ParentSpanID
		}
		if graph.Edges[i].ChildSpanID != graph.Edges[j].ChildSpanID {
			return graph.Edges[i].ChildSpanID < graph.Edges[j].ChildSpanID
		}
		return relationRank(graph.Edges[i].Relation) < relationRank(graph.Edges[j].Relation)
	})
	sort.Strings(graph.Roots)
	return graph
}
