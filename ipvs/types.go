// Package ipvs implements an embeddable IPVS rule diff planner and a
// simulated data plane for a node network proxy (kube-proxy IPVS mode
// style). It translates Services and EndpointSlices into desired IPVS
// virtual/real servers, computes minimal ordered reconcile operations
// with graceful termination, and simulates packet forwarding with
// WRR/LC scheduling and ClientIP session affinity.
package ipvs

import (
	"net"
	"strconv"
	"time"
)

// Protocol is a L4 protocol carried by a Service port.
type Protocol string

const (
	ProtocolTCP  Protocol = "TCP"
	ProtocolUDP  Protocol = "UDP"
	ProtocolSCTP Protocol = "SCTP"
)

// TrafficPolicy mirrors externalTrafficPolicy.
type TrafficPolicy string

const (
	TrafficPolicyCluster TrafficPolicy = "Cluster"
	TrafficPolicyLocal   TrafficPolicy = "Local"
)

// IPVS schedulers supported by the simulated data plane.
const (
	SchedulerRR  = "rr"
	SchedulerWRR = "wrr"
	SchedulerLC  = "lc"
)

// Session affinity types.
const (
	AffinityNone     = "None"
	AffinityClientIP = "ClientIP"
)

// defaultClientIPTimeoutSeconds mirrors the Kubernetes default (3h).
const defaultClientIPTimeoutSeconds = 10800

// ---------------------------------------------------------------------------
// Input model (control-plane objects)
// ---------------------------------------------------------------------------

// ServicePort describes one exposed port of a Service.
type ServicePort struct {
	Name       string
	Protocol   Protocol
	Port       int32 // service port
	TargetPort int32 // resolved port on endpoints (fallback when unnamed)
	NodePort   int32 // 0 when not applicable
}

// SessionAffinity holds the Service session affinity configuration.
type SessionAffinity struct {
	Type           string // AffinityNone or AffinityClientIP
	TimeoutSeconds int32  // 0 means the Kubernetes default
}

// Service is the subset of a Kubernetes Service the planner needs.
type Service struct {
	Namespace string
	Name      string
	Type      string // ClusterIP | NodePort | LoadBalancer

	ClusterIPs      []string // dual-stack capable
	ExternalIPs     []string
	LoadBalancerIPs []string

	Ports                 []ServicePort
	ExternalTrafficPolicy TrafficPolicy // "" behaves as Cluster
	SessionAffinity       SessionAffinity
	Scheduler             string // "" defaults to rr; wrr | lc supported
	HealthCheckNodePort   int32  // only meaningful with Local policy
}

// ID returns the canonical namespace/name identifier.
func (s *Service) ID() string { return s.Namespace + "/" + s.Name }

// EndpointPort is a named port declaration on an EndpointSlice.
type EndpointPort struct {
	Name     string
	Protocol Protocol
	Port     int32
}

// Endpoint is a single backend of an EndpointSlice.
type Endpoint struct {
	Addresses   []string
	NodeName    string
	Ready       bool
	Serving     bool
	Terminating bool
}

// EndpointSlice is the subset of a discovery.EndpointSlice we consume.
type EndpointSlice struct {
	ServiceName string // namespace/name of the owning Service
	AddressType string // "IPv4" | "IPv6"
	Ports       []EndpointPort
	Endpoints   []Endpoint
}

// ---------------------------------------------------------------------------
// IPVS table model (data-plane state)
// ---------------------------------------------------------------------------

// VSKey uniquely identifies a virtual server.
type VSKey struct {
	Address  string
	Port     int32
	Protocol Protocol
}

func (k VSKey) String() string {
	return net.JoinHostPort(k.Address, strconv.Itoa(int(k.Port))) + "/" + string(k.Protocol)
}

// RSKey uniquely identifies a real server attached to a virtual server.
type RSKey struct {
	VS      VSKey
	Address string
	Port    int32
}

func (k RSKey) String() string {
	return k.VS.String() + "->" + net.JoinHostPort(k.Address, strconv.Itoa(int(k.Port)))
}

// VirtualServer is one IPVS virtual service entry.
type VirtualServer struct {
	Key             VSKey
	Scheduler       string
	AffinityTimeout time.Duration // 0 disables session affinity
	ServiceID       string
	PortName        string
	External        bool // external-facing (NodePort/LB/ExternalIP)
}

func (a *VirtualServer) sameConfig(b *VirtualServer) bool {
	return a.Scheduler == b.Scheduler &&
		a.AffinityTimeout == b.AffinityTimeout &&
		a.ServiceID == b.ServiceID &&
		a.PortName == b.PortName &&
		a.External == b.External
}

// RealServer is one IPVS real server (backend) entry.
type RealServer struct {
	Key         RSKey
	Weight      int32 // 0 = draining, no new connections
	Masquerade  bool  // cross-node/external traffic needs SNAT
	Local       bool  // backend pod runs on this node
	Terminating bool

	// Data-plane maintained counters (never set by the planner).
	ActiveConns   int32
	InactiveConns int32

	// TerminatingSince records when graceful termination started.
	TerminatingSince time.Time
}

func (a *RealServer) sameConfig(b *RealServer) bool {
	return a.Weight == b.Weight &&
		a.Masquerade == b.Masquerade &&
		a.Local == b.Local &&
		a.Terminating == b.Terminating
}

// Table is a full snapshot of the IPVS-relevant node state.
type Table struct {
	VirtualServers  map[VSKey]*VirtualServer
	RealServers     map[RSKey]*RealServer
	MasqueradeCIDRs map[string]bool // SNAT/masquerade set (source CIDRs)
	HealthChecks    map[int32]int   // healthz node port -> healthy local endpoints
}

// NewTable returns an empty initialized table.
func NewTable() *Table {
	return &Table{
		VirtualServers:  map[VSKey]*VirtualServer{},
		RealServers:     map[RSKey]*RealServer{},
		MasqueradeCIDRs: map[string]bool{},
		HealthChecks:    map[int32]int{},
	}
}

// Clone returns a deep copy of the table.
func (t *Table) Clone() *Table {
	out := NewTable()
	for k, v := range t.VirtualServers {
		cp := *v
		out.VirtualServers[k] = &cp
	}
	for k, v := range t.RealServers {
		cp := *v
		out.RealServers[k] = &cp
	}
	for k, v := range t.MasqueradeCIDRs {
		out.MasqueradeCIDRs[k] = v
	}
	for k, v := range t.HealthChecks {
		out.HealthChecks[k] = v
	}
	return out
}

// familyOf returns "IPv4", "IPv6" or "" for an unparseable address.
func familyOf(ip string) string {
	parsed := net.ParseIP(ip)
	if parsed == nil {
		return ""
	}
	if parsed.To4() != nil {
		return "IPv4"
	}
	return "IPv6"
}
