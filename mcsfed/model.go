// Package mcsfed is a zero-dependency (Go standard library only) MCS
// (Multi-Cluster Services) federation aggregation and deterministic conflict
// adjudication core.
//
// It is intended to be imported by the multi-cluster control-plane reconciler
// that feeds one ServiceExport declaration per member cluster for a given
// (namespace, name) service. The package implements the three federation
// contracts:
//
//  1. Deterministic attribute adjudication by oldest creationTimestamp,
//     with clusterID lexicographic tie-break. The winning declaration fixes
//     the federated Service type (ClusterSetIP/Headless), session affinity
//     and port attributes; structured Conflict conditions are emitted for
//     every losing export and compatible ports are merged into a union.
//  2. Withdrawal / heartbeat-expiry re-election. The stateful Federation
//     registry drops removed or stale exports and recomputes the whole result
//     (election, conditions and synthetic ServiceImport) from the remaining
//     legal exports, so old winner attributes cannot linger.
//  3. Cross-cluster endpoint fusion with integer-weight conservation and
//     Headless (clusterID, hostname) uniqueness validation for
//     <hostname>.<clusterid>.<svc>.<ns>.svc.clusterset.local records.
package mcsfed

import (
	"fmt"
	"strings"
	"time"
)

// ClustersetDomain is the DNS suffix of the unified clusterset service view.
const ClustersetDomain = "svc.clusterset.local"

// RuleCreationTimestamp and RuleClusterID identify the decisive election rule
// recorded on each ElectionRank.
const (
	RuleCreationTimestamp = "creationTimestamp"
	RuleClusterID         = "clusterID"
)

// ConditionConflictType is the structured condition type emitted on
// conflicting / losing ServiceExport statuses.
const ConditionConflictType = "Conflict"

// ServiceType is the federated service type, mirroring the MCS
// ServiceImport spec type.
type ServiceType string

const (
	// ServiceTypeClusterSetIP is the default virtual-IP federated service.
	ServiceTypeClusterSetIP ServiceType = "ClusterSetIP"
	// ServiceTypeHeadless is a headless federated service with per-endpoint DNS.
	ServiceTypeHeadless ServiceType = "Headless"
)

// SessionAffinity mirrors v1.ServiceSpec.SessionAffinity.
type SessionAffinity string

const (
	SessionAffinityNone     SessionAffinity = "None"
	SessionAffinityClientIP SessionAffinity = "ClientIP"
)

// Protocol mirrors v1.Protocol.
type Protocol string

const (
	ProtocolTCP  Protocol = "TCP"
	ProtocolUDP  Protocol = "UDP"
	ProtocolSCTP Protocol = "SCTP"
)

// Key identifies a federated service by its namespace and name, shared by
// every member cluster declaration.
type Key struct {
	Namespace string `json:"namespace"`
	Name      string `json:"name"`
}

// String returns the canonical "namespace/name" identifier.
func (k Key) String() string { return k.Namespace + "/" + k.Name }

// DNSName builds the Headless clusterset record name
// <hostname>.<clusterID>.<service>.<namespace>.svc.clusterset.local.
func DNSName(hostname, clusterID string, key Key) string {
	return strings.Join([]string{
		hostname,
		clusterID,
		key.Name,
		key.Namespace,
		ClustersetDomain,
	}, ".")
}

// Port is one declared service port from a member cluster export.
type Port struct {
	// Name is the port name (RFC 1123 label), optional but normally set.
	Name string `json:"name,omitempty"`
	// Port is the numeric service port.
	Port int32 `json:"port"`
	// Protocol is TCP/UDP/SCTP; empty is normalized to TCP.
	Protocol Protocol `json:"protocol,omitempty"`
	// AppProtocol is the optional application protocol (e.g. "http", "grpc").
	AppProtocol string `json:"appProtocol,omitempty"`
}

// identityKey returns the merge identity of a port: (numeric port, protocol).
// Name and AppProtocol are attributes adjudicated under this identity.
func (p Port) identityKey() string {
	return fmt.Sprintf("%d/%s", p.Port, normalizeProtocol(p.Protocol))
}

// Endpoint is one ready (or not-ready) member cluster endpoint.
type Endpoint struct {
	// ClusterID is the owning member cluster; when empty it is inherited
	// from the enclosing ServiceExport.
	ClusterID string `json:"clusterID,omitempty"`
	// Hostname is the endpoint hostname used for Headless DNS records.
	Hostname string `json:"hostname,omitempty"`
	// IP is the endpoint address.
	IP string `json:"ip,omitempty"`
	// Ready marks whether the endpoint is included in the fused view.
	Ready bool `json:"ready"`
	// Weight is the integer topology weight. Non-positive values are
	// replaced by the configured default (1 unless overridden). Weights are
	// summed, never normalized, so the topology totals conserve weight.
	Weight int `json:"weight"`
	// Zone and NodeName are optional topology hints carried through.
	Zone     string `json:"zone,omitempty"`
	NodeName string `json:"nodeName,omitempty"`
}

// ServiceExport is the per-member-cluster declaration fed to the aggregator
// by the control-plane tuner. It combines the MCS ServiceExport metadata
// (including creationTimestamp) with the observed Service attributes and
// its ready endpoints.
type ServiceExport struct {
	Namespace         string    `json:"namespace"`
	Name              string    `json:"name"`
	ClusterID         string    `json:"clusterID"`
	CreationTimestamp time.Time `json:"creationTimestamp"`
	// LastHeartbeat is the member heartbeat time used for liveness expiry.
	// A zero value means liveness is not tracked for this declaration.
	LastHeartbeat time.Time `json:"lastHeartbeat,omitempty"`

	Type            ServiceType     `json:"type"`
	SessionAffinity SessionAffinity `json:"sessionAffinity"`
	Ports           []Port          `json:"ports"`
	Endpoints       []Endpoint      `json:"endpoints,omitempty"`
}

// ConditionStatus is the status of a structured condition.
type ConditionStatus string

const (
	ConditionTrue    ConditionStatus = "True"
	ConditionFalse   ConditionStatus = "False"
	ConditionUnknown ConditionStatus = "Unknown"
)

// ConflictReason enumerates the deterministic conflict / outcome reasons.
type ConflictReason string

const (
	// ReasonServiceTypeMismatch: ClusterSetIP vs Headless divergence.
	ReasonServiceTypeMismatch ConflictReason = "ServiceTypeMismatch"
	// ReasonSessionAffinityMismatch: session affinity policy divergence.
	ReasonSessionAffinityMismatch ConflictReason = "SessionAffinityMismatch"
	// ReasonPortNameMismatch: same (port, protocol) but different port name.
	ReasonPortNameMismatch ConflictReason = "PortNameMismatch"
	// ReasonPortAppProtocolMismatch: same (port, protocol) but different appProtocol.
	ReasonPortAppProtocolMismatch ConflictReason = "PortAppProtocolMismatch"
	// ReasonHeadlessHostnameCollision: duplicate (clusterID, hostname) record.
	ReasonHeadlessHostnameCollision ConflictReason = "HeadlessHostnameCollision"
	// ReasonElectionLost: compatible export that nevertheless lost the
	// deterministic election; emitted so every loser gets a Conflict condition.
	ReasonElectionLost ConflictReason = "ElectionLost"
)

// ConflictCondition is the structured status condition attached to a losing
// (or conflicting) ServiceExport. Every field is deterministic and the
// Fingerprint uniquely identifies the condition for stable ordering / dedup.
type ConflictCondition struct {
	Type        string          `json:"type"`
	Status      ConditionStatus `json:"status"`
	Reason      ConflictReason  `json:"reason"`
	Message     string          `json:"message"`
	Namespace   string          `json:"namespace"`
	Name        string          `json:"name"`
	ClusterID   string          `json:"clusterID"`
	Winner      string          `json:"winnerClusterID,omitempty"`
	Port        int32           `json:"port,omitempty"`
	Protocol    Protocol        `json:"protocol,omitempty"`
	Expected    string          `json:"expected,omitempty"`
	Actual      string          `json:"actual,omitempty"`
	ObservedAt  time.Time       `json:"observedAt"`
	Fingerprint string          `json:"fingerprint"`
}

// ElectionRank is one entry of the deterministic election ordering.
type ElectionRank struct {
	Rank              int       `json:"rank"`
	ClusterID         string    `json:"clusterID"`
	CreationTimestamp time.Time `json:"creationTimestamp"`
	DecisiveRule      string    `json:"decisiveRule"`
}

// ResolvedPort is one adjudicated port in the federated union.
type ResolvedPort struct {
	Name             string   `json:"name,omitempty"`
	Port             int32    `json:"port"`
	Protocol         Protocol `json:"protocol"`
	AppProtocol      string   `json:"appProtocol,omitempty"`
	IdentityKey      string   `json:"identityKey"`
	SourceClusterIDs []string `json:"sourceClusterIDs"`
}

// ResolvedSpec is the adjudicated federated service specification.
type ResolvedSpec struct {
	Type            ServiceType     `json:"type"`
	SessionAffinity SessionAffinity `json:"sessionAffinity"`
	Ports           []ResolvedPort  `json:"ports"`
}

// DNSRecord is one fused Headless clusterset DNS record.
type DNSRecord struct {
	Hostname  string `json:"hostname"`
	ClusterID string `json:"clusterID"`
	Namespace string `json:"namespace"`
	Service   string `json:"service"`
	FQDN      string `json:"fqdn"`
	IP        string `json:"ip"`
	Weight    int    `json:"weight"`
}

// CollisionRecord is one endpoint address participating in a hostname collision.
type CollisionRecord struct {
	IP     string `json:"ip"`
	Weight int    `json:"weight"`
}

// HostnameCollision reports duplicate (clusterID, hostname) Headless records.
type HostnameCollision struct {
	ClusterID   string            `json:"clusterID"`
	Hostname    string            `json:"hostname"`
	DNSName     string            `json:"dnsName"`
	Records     []CollisionRecord `json:"records"`
	Fingerprint string            `json:"fingerprint"`
}

// WeightedEndpoint is one endpoint in the topology view with its integer weight.
type WeightedEndpoint struct {
	ClusterID string `json:"clusterID"`
	Hostname  string `json:"hostname"`
	IP        string `json:"ip"`
	Weight    int    `json:"weight"`
	DNSName   string `json:"dnsName,omitempty"`
	Zone      string `json:"zone,omitempty"`
	NodeName  string `json:"nodeName,omitempty"`
}

// ClusterTopology is the per-member-cluster slice of the topology view.
type ClusterTopology struct {
	ClusterID     string             `json:"clusterID"`
	EndpointCount int                `json:"endpointCount"`
	Weight        int                `json:"weight"`
	Endpoints     []WeightedEndpoint `json:"endpoints"`
}

// TopologyView is the integer-weight-conserving cross-cluster endpoint view.
type TopologyView struct {
	Namespace      string            `json:"namespace"`
	Name           string            `json:"name"`
	TotalEndpoints int               `json:"totalEndpoints"`
	TotalWeight    int               `json:"totalWeight"`
	Clusters       []ClusterTopology `json:"clusters"`
}

// CheckConservation verifies that every cluster weight and the total weight
// equal the sums of their endpoint integer weights.
func (t *TopologyView) CheckConservation() error {
	if t == nil {
		return fmt.Errorf("mcsfed: nil topology view")
	}
	clusterSum := 0
	endpointCount := 0
	for _, cluster := range t.Clusters {
		weightSum := 0
		for _, ep := range cluster.Endpoints {
			weightSum += ep.Weight
		}
		if weightSum != cluster.Weight {
			return fmt.Errorf("mcsfed: cluster %q weight %d does not match endpoint weight sum %d",
				cluster.ClusterID, cluster.Weight, weightSum)
		}
		if len(cluster.Endpoints) != cluster.EndpointCount {
			return fmt.Errorf("mcsfed: cluster %q endpointCount %d does not match %d endpoints",
				cluster.ClusterID, cluster.EndpointCount, len(cluster.Endpoints))
		}
		clusterSum += cluster.Weight
		endpointCount += cluster.EndpointCount
	}
	if clusterSum != t.TotalWeight {
		return fmt.Errorf("mcsfed: totalWeight %d does not match cluster weight sum %d", t.TotalWeight, clusterSum)
	}
	if endpointCount != t.TotalEndpoints {
		return fmt.Errorf("mcsfed: totalEndpoints %d does not match cluster endpoint count sum %d",
			t.TotalEndpoints, endpointCount)
	}
	return nil
}

// ObjectMeta is the minimal metadata carried by the synthetic ServiceImport.
type ObjectMeta struct {
	Namespace         string            `json:"namespace,omitempty"`
	Name              string            `json:"name,omitempty"`
	CreationTimestamp time.Time         `json:"creationTimestamp,omitempty"`
	Labels            map[string]string `json:"labels,omitempty"`
	Annotations       map[string]string `json:"annotations,omitempty"`
}

// ServiceImportPort is a port in the synthetic MCS ServiceImport spec.
type ServiceImportPort struct {
	Name        string   `json:"name,omitempty"`
	Port        int32    `json:"port"`
	Protocol    Protocol `json:"protocol"`
	AppProtocol string   `json:"appProtocol,omitempty"`
}

// ServiceImportCluster records a member cluster contributing to the import.
type ServiceImportCluster struct {
	Name string `json:"name"`
}

// ServiceImportStatus is the recomputed status of the synthetic import.
type ServiceImportStatus struct {
	Clusters   []ServiceImportCluster `json:"clusters,omitempty"`
	Conditions []ConflictCondition    `json:"conditions,omitempty"`
}

// ServiceImport is the synthetic MCS ServiceImport the tuner can apply to the
// clusterset control plane. It uses the standard MCS API version/kind.
type ServiceImport struct {
	APIVersion string              `json:"apiVersion"`
	Kind       string              `json:"kind"`
	Metadata   ObjectMeta          `json:"metadata"`
	Spec       ServiceImportSpec   `json:"spec"`
	Status     ServiceImportStatus `json:"status"`
}

// ServiceImportSpec is the adjudicated import specification.
type ServiceImportSpec struct {
	Type            ServiceType         `json:"type"`
	SessionAffinity SessionAffinity     `json:"sessionAffinity,omitempty"`
	Ports           []ServiceImportPort `json:"ports"`
}

// Result is the complete deterministic aggregation output for one Key.
type Result struct {
	Key           Key
	ObservedAt    time.Time
	WinnerCluster string
	Election      []ElectionRank
	Spec          ResolvedSpec
	Import        *ServiceImport
	// Conditions maps every member clusterID to its structured Conflict
	// conditions (empty slice for a clean winner). Every losing cluster has
	// at least one condition.
	Conditions map[string][]ConflictCondition
	// ConflictList is the flat, globally sorted list of all conditions.
	ConflictList []ConflictCondition
	// Endpoints is the sorted fusion of all ready member endpoints.
	Endpoints []Endpoint
	Topology  *TopologyView
	// DNSRecords is populated for Headless services (one record per ready
	// endpoint, sorted by FQDN/IP).
	DNSRecords []DNSRecord
	// Collisions lists Headless (clusterID, hostname) uniqueness violations.
	Collisions []HostnameCollision
	// MemberClusters is the sorted list of all participating cluster IDs.
	MemberClusters []string
	// ConflictCount is the number of structured conditions emitted.
	ConflictCount int
}

func normalizeProtocol(p Protocol) Protocol {
	if p == "" {
		return ProtocolTCP
	}
	return Protocol(strings.ToUpper(strings.TrimSpace(string(p))))
}

func normalizeServiceType(t ServiceType) ServiceType {
	if t == "" {
		return ServiceTypeClusterSetIP
	}
	return ServiceType(strings.TrimSpace(string(t)))
}

func normalizeAffinity(a SessionAffinity) SessionAffinity {
	if a == "" {
		return SessionAffinityNone
	}
	return SessionAffinity(strings.TrimSpace(string(a)))
}

// appProtocolEqual compares appProtocol values case-insensitively after
// trimming; the resolved (winner) spelling is retained in the output.
func appProtocolEqual(a, b string) bool {
	return strings.EqualFold(strings.TrimSpace(a), strings.TrimSpace(b))
}
