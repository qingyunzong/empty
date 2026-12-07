package mcsfed

import (
	"errors"
	"fmt"
	"sort"
	"strings"
	"time"
)

// ErrNoExports is returned by Aggregate when no declarations are provided.
var ErrNoExports = errors.New("mcsfed: at least one ServiceExport is required")

// ErrInvalidKey is returned when the aggregation key is incomplete.
var ErrInvalidKey = errors.New("mcsfed: namespace and name must be non-empty")

type aggregateConfig struct {
	observedAt            time.Time
	defaultEndpointWeight int
}

// Option configures an Aggregate call.
type Option func(*aggregateConfig)

// WithObservedAt fixes the observation timestamp stamped on every condition.
// Tests and deterministic reconciliation should pass a fixed clock value.
func WithObservedAt(at time.Time) Option {
	return func(c *aggregateConfig) { c.observedAt = at }
}

// WithDefaultEndpointWeight sets the integer weight used for endpoints whose
// Weight is non-positive. The built-in default is 1.
func WithDefaultEndpointWeight(weight int) Option {
	return func(c *aggregateConfig) {
		if weight > 0 {
			c.defaultEndpointWeight = weight
		}
	}
}

func defaultAggregateConfig() aggregateConfig {
	return aggregateConfig{
		observedAt:            time.Now().UTC(),
		defaultEndpointWeight: 1,
	}
}

type rankedExport struct {
	export ServiceExport
	rank   ElectionRank
}

// Aggregate runs the full deterministic federation merge for one Key over the
// given member declarations. The input slice order never affects the result:
// declarations are always re-sorted by the election rule and every output
// slice is deterministically ordered.
func Aggregate(key Key, exports []ServiceExport, opts ...Option) (*Result, error) {
	cfg := defaultAggregateConfig()
	for _, opt := range opts {
		opt(&cfg)
	}
	if cfg.observedAt.IsZero() {
		cfg.observedAt = time.Now().UTC()
	} else {
		cfg.observedAt = cfg.observedAt.UTC()
	}

	if strings.TrimSpace(key.Namespace) == "" || strings.TrimSpace(key.Name) == "" {
		return nil, ErrInvalidKey
	}
	if len(exports) == 0 {
		return nil, ErrNoExports
	}

	normalized := make([]ServiceExport, 0, len(exports))
	seenClusters := make(map[string]struct{}, len(exports))
	for i := range exports {
		export, err := normalizeExport(key, exports[i])
		if err != nil {
			return nil, fmt.Errorf("mcsfed: export index %d: %w", i, err)
		}
		if _, dup := seenClusters[export.ClusterID]; dup {
			return nil, fmt.Errorf("mcsfed: duplicate ServiceExport for cluster %q", export.ClusterID)
		}
		seenClusters[export.ClusterID] = struct{}{}
		normalized = append(normalized, export)
	}

	ranked := elect(normalized)
	winner := ranked[0].export

	conditions := make([]ConflictCondition, 0)

	// Contract 1: adjudicate type and session affinity from the winner.
	resolved := ResolvedSpec{
		Type:            winner.Type,
		SessionAffinity: winner.SessionAffinity,
		Ports:           mergePorts(ranked, key, cfg.observedAt, &conditions),
	}

	for _, entry := range ranked[1:] {
		loser := entry.export
		if loser.Type != resolved.Type {
			conditions = append(conditions, newCondition(key, loser.ClusterID, winner.ClusterID,
				ReasonServiceTypeMismatch, ConditionTrue,
				fmt.Sprintf("service type conflict: winner %q declares %s, this export declares %s; federated view follows the winner",
					winner.ClusterID, resolved.Type, loser.Type),
				ConflictDetail{Expected: string(resolved.Type), Actual: string(loser.Type), ObservedAt: cfg.observedAt}))
		}
		if loser.SessionAffinity != resolved.SessionAffinity {
			conditions = append(conditions, newCondition(key, loser.ClusterID, winner.ClusterID,
				ReasonSessionAffinityMismatch, ConditionTrue,
				fmt.Sprintf("session affinity divergence: winner %q declares %s, this export declares %s; federated view follows the winner",
					winner.ClusterID, resolved.SessionAffinity, loser.SessionAffinity),
				ConflictDetail{Expected: string(resolved.SessionAffinity), Actual: string(loser.SessionAffinity), ObservedAt: cfg.observedAt}))
		}
	}

	// Guarantee a structured Conflict condition for every losing export even when
	// all attributes happen to be compatible (pure election loss).
	clustersWithConditions := make(map[string]bool)
	for _, cond := range conditions {
		clustersWithConditions[cond.ClusterID] = true
	}
	for _, entry := range ranked[1:] {
		if !clustersWithConditions[entry.export.ClusterID] {
			conditions = append(conditions, newCondition(key, entry.export.ClusterID, winner.ClusterID,
				ReasonElectionLost, ConditionTrue,
				fmt.Sprintf("export lost deterministic election: winner %q was created at %s (rule %s); this export is fully compatible and its ports are retained in the union",
					winner.ClusterID, winner.CreationTimestamp.Format(time.RFC3339Nano), entry.rank.DecisiveRule),
				ConflictDetail{ObservedAt: cfg.observedAt}))
		}
	}

	endpoints, topology, dnsRecords, collisions := fuseEndpoints(key, ranked, resolved.Type, cfg)
	for _, collision := range collisions {
		conditions = append(conditions, newCondition(key, collision.ClusterID, winner.ClusterID,
			ReasonHeadlessHostnameCollision, ConditionTrue,
			fmt.Sprintf("Headless record collision at %s: %d endpoint(s) share (clusterID=%q, hostname=%q); DNS name %s is not unique",
				collision.DNSName, len(collision.Records), collision.ClusterID, collision.Hostname, collision.DNSName),
			ConflictDetail{
				Expected:   "unique (clusterID, hostname)",
				Actual:     fmt.Sprintf("%d colliding records", len(collision.Records)),
				Port:       0,
				Protocol:   "",
				ObservedAt: cfg.observedAt,
			}))
	}

	sortConditions(conditions)

	memberClusters := make([]string, 0, len(ranked))
	conditionMap := make(map[string][]ConflictCondition, len(ranked))
	for _, entry := range ranked {
		memberClusters = append(memberClusters, entry.export.ClusterID)
		conditionMap[entry.export.ClusterID] = []ConflictCondition{}
	}
	for _, cond := range conditions {
		conditionMap[cond.ClusterID] = append(conditionMap[cond.ClusterID], cond)
	}

	imported := buildServiceImport(key, resolved, memberClusters, conditions, cfg.observedAt)

	return &Result{
		Key:            key,
		ObservedAt:     cfg.observedAt,
		WinnerCluster:  winner.ClusterID,
		Election:       ranksOf(ranked),
		Spec:           resolved,
		Import:         imported,
		Conditions:     conditionMap,
		ConflictList:   conditions,
		Endpoints:      endpoints,
		Topology:       topology,
		DNSRecords:     dnsRecords,
		Collisions:     collisions,
		MemberClusters: memberClusters,
		ConflictCount:  len(conditions),
	}, nil
}

func normalizeExport(key Key, export ServiceExport) (ServiceExport, error) {
	if strings.TrimSpace(export.Namespace) == "" {
		export.Namespace = key.Namespace
	}
	if export.Namespace != key.Namespace {
		return export, fmt.Errorf("namespace %q does not match aggregation key %q", export.Namespace, key.Namespace)
	}
	if strings.TrimSpace(export.Name) == "" {
		export.Name = key.Name
	}
	if export.Name != key.Name {
		return export, fmt.Errorf("service name %q does not match aggregation key %q", export.Name, key.Name)
	}
	if strings.TrimSpace(export.ClusterID) == "" {
		return export, errors.New("clusterID must be non-empty")
	}
	export.ClusterID = strings.TrimSpace(export.ClusterID)
	export.Type = normalizeServiceType(export.Type)
	if export.Type != ServiceTypeClusterSetIP && export.Type != ServiceTypeHeadless {
		return export, fmt.Errorf("unsupported service type %q", export.Type)
	}
	export.SessionAffinity = normalizeAffinity(export.SessionAffinity)
	if export.SessionAffinity != SessionAffinityNone && export.SessionAffinity != SessionAffinityClientIP {
		return export, fmt.Errorf("unsupported session affinity %q", export.SessionAffinity)
	}

	normalizedPorts := make([]Port, 0, len(export.Ports))
	for i, port := range export.Ports {
		if port.Port <= 0 || port.Port > 65535 {
			return export, fmt.Errorf("port index %d has invalid numeric port %d", i, port.Port)
		}
		port.Protocol = normalizeProtocol(port.Protocol)
		if port.Protocol != ProtocolTCP && port.Protocol != ProtocolUDP && port.Protocol != ProtocolSCTP {
			return export, fmt.Errorf("unsupported protocol %q on port %d", port.Protocol, port.Port)
		}
		port.Name = strings.TrimSpace(port.Name)
		port.AppProtocol = strings.TrimSpace(port.AppProtocol)
		normalizedPorts = append(normalizedPorts, port)
	}
	sort.SliceStable(normalizedPorts, func(i, j int) bool {
		if normalizedPorts[i].Port != normalizedPorts[j].Port {
			return normalizedPorts[i].Port < normalizedPorts[j].Port
		}
		return normalizedPorts[i].Protocol < normalizedPorts[j].Protocol
	})

	normalizedEndpoints := make([]Endpoint, 0, len(export.Endpoints))
	for _, ep := range export.Endpoints {
		if ep.ClusterID == "" {
			ep.ClusterID = export.ClusterID
		}
		ep.ClusterID = strings.TrimSpace(ep.ClusterID)
		normalizedEndpoints = append(normalizedEndpoints, ep)
	}
	export.Ports = normalizedPorts
	export.Endpoints = normalizedEndpoints
	return export, nil
}

// elect returns declarations sorted by (creationTimestamp asc, clusterID asc)
// and attaches the decisive rule for each rank.
func elect(exports []ServiceExport) []rankedExport {
	entries := make([]rankedExport, len(exports))
	for i, export := range exports {
		entries[i] = rankedExport{export: export}
	}
	sort.SliceStable(entries, func(i, j int) bool {
		ti := entries[i].export.CreationTimestamp
		tj := entries[j].export.CreationTimestamp
		if !ti.Equal(tj) {
			return ti.Before(tj)
		}
		return entries[i].export.ClusterID < entries[j].export.ClusterID
	})

	// Identify timestamp tie groups so ranks inside them record clusterID
	// as the decisive rule.
	tieGroups := make(map[time.Time]int)
	for _, entry := range entries {
		tieGroups[entry.export.CreationTimestamp]++
	}
	for i := range entries {
		rule := RuleCreationTimestamp
		if tieGroups[entries[i].export.CreationTimestamp] > 1 {
			rule = RuleClusterID
		}
		entries[i].rank = ElectionRank{
			Rank:              i + 1,
			ClusterID:         entries[i].export.ClusterID,
			CreationTimestamp: entries[i].export.CreationTimestamp,
			DecisiveRule:      rule,
		}
	}
	return entries
}

func ranksOf(entries []rankedExport) []ElectionRank {
	ranks := make([]ElectionRank, len(entries))
	for i, entry := range entries {
		ranks[i] = entry.rank
	}
	return ranks
}

// mergePorts builds the compatible port union in election-priority order: the
// first declaration of a (port, protocol) key owns its Name/AppProtocol and
// every later divergent declaration produces structured Conflict conditions.
func mergePorts(entries []rankedExport, key Key, observedAt time.Time, conditions *[]ConflictCondition) []ResolvedPort {
	byKey := make(map[string]*ResolvedPort)
	keys := make([]string, 0)

	for _, entry := range entries {
		export := entry.export
		for _, port := range export.Ports {
			identity := port.identityKey()
			resolved, exists := byKey[identity]
			if !exists {
				byKey[identity] = &ResolvedPort{
					Name:             port.Name,
					Port:             port.Port,
					Protocol:         port.Protocol,
					AppProtocol:      port.AppProtocol,
					IdentityKey:      identity,
					SourceClusterIDs: []string{export.ClusterID},
				}
				keys = append(keys, identity)
				continue
			}
			resolved.SourceClusterIDs = append(resolved.SourceClusterIDs, export.ClusterID)

			if port.Name != resolved.Name {
				*conditions = append(*conditions, newCondition(key, export.ClusterID, winnerCluster(entries),
					ReasonPortNameMismatch, ConditionTrue,
					fmt.Sprintf("port %d/%s name mismatch: resolved %q (from highest-priority export) vs this export %q",
						port.Port, port.Protocol, resolved.Name, port.Name),
					ConflictDetail{
						Expected:   resolved.Name,
						Actual:     port.Name,
						Port:       port.Port,
						Protocol:   port.Protocol,
						ObservedAt: observedAt,
					}))
			}
			if !appProtocolEqual(port.AppProtocol, resolved.AppProtocol) {
				*conditions = append(*conditions, newCondition(key, export.ClusterID, winnerCluster(entries),
					ReasonPortAppProtocolMismatch, ConditionTrue,
					fmt.Sprintf("port %d/%s appProtocol mismatch: resolved %q vs this export %q",
						port.Port, port.Protocol, resolved.AppProtocol, port.AppProtocol),
					ConflictDetail{
						Expected:   resolved.AppProtocol,
						Actual:     port.AppProtocol,
						Port:       port.Port,
						Protocol:   port.Protocol,
						ObservedAt: observedAt,
					}))
			}
		}
	}

	ports := make([]ResolvedPort, 0, len(keys))
	for _, identity := range keys {
		ports = append(ports, *byKey[identity])
	}
	sort.SliceStable(ports, func(i, j int) bool {
		if ports[i].Port != ports[j].Port {
			return ports[i].Port < ports[j].Port
		}
		if ports[i].Protocol != ports[j].Protocol {
			return ports[i].Protocol < ports[j].Protocol
		}
		return ports[i].Name < ports[j].Name
	})
	return ports
}

func winnerCluster(entries []rankedExport) string {
	if len(entries) == 0 {
		return ""
	}
	return entries[0].export.ClusterID
}

// ConflictDetail carries the structured comparison fields for a condition.
type ConflictDetail struct {
	Expected   string
	Actual     string
	Port       int32
	Protocol   Protocol
	ObservedAt time.Time
}

func newCondition(key Key, clusterID, winner string, reason ConflictReason, status ConditionStatus, message string, detail ConflictDetail) ConflictCondition {
	cond := ConflictCondition{
		Type:       ConditionConflictType,
		Status:     status,
		Reason:     reason,
		Message:    message,
		Namespace:  key.Namespace,
		Name:       key.Name,
		ClusterID:  clusterID,
		Winner:     winner,
		Port:       detail.Port,
		Protocol:   detail.Protocol,
		Expected:   detail.Expected,
		Actual:     detail.Actual,
		ObservedAt: detail.ObservedAt,
	}
	cond.Fingerprint = conditionFingerprint(cond)
	return cond
}

func conditionFingerprint(c ConflictCondition) string {
	return strings.Join([]string{
		c.Namespace,
		c.Name,
		c.ClusterID,
		string(c.Reason),
		fmt.Sprintf("%d", c.Port),
		string(c.Protocol),
		c.Expected,
		c.Actual,
	}, "|")
}

func sortConditions(conditions []ConflictCondition) {
	sort.SliceStable(conditions, func(i, j int) bool {
		return conditions[i].Fingerprint < conditions[j].Fingerprint
	})
}

func buildServiceImport(key Key, spec ResolvedSpec, memberClusters []string, conditions []ConflictCondition, observedAt time.Time) *ServiceImport {
	ports := make([]ServiceImportPort, 0, len(spec.Ports))
	for _, port := range spec.Ports {
		ports = append(ports, ServiceImportPort{
			Name:        port.Name,
			Port:        port.Port,
			Protocol:    port.Protocol,
			AppProtocol: port.AppProtocol,
		})
	}
	clusters := make([]ServiceImportCluster, 0, len(memberClusters))
	for _, clusterID := range memberClusters {
		clusters = append(clusters, ServiceImportCluster{Name: clusterID})
	}
	condCopy := make([]ConflictCondition, len(conditions))
	copy(condCopy, conditions)
	return &ServiceImport{
		APIVersion: "multicluster.x-k8s.io/v1alpha1",
		Kind:       "ServiceImport",
		Metadata: ObjectMeta{
			Namespace:         key.Namespace,
			Name:              key.Name,
			CreationTimestamp: observedAt,
		},
		Spec: ServiceImportSpec{
			Type:            spec.Type,
			SessionAffinity: spec.SessionAffinity,
			Ports:           ports,
		},
		Status: ServiceImportStatus{
			Clusters:   clusters,
			Conditions: condCopy,
		},
	}
}
