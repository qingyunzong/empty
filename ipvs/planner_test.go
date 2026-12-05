package ipvs

import "testing"

func testPlanner() *Planner {
	return &Planner{
		NodeName:        "node-a",
		NodeIPs:         []string{"192.168.0.10", "fd00::a"},
		MasqueradeCIDRs: []string{"10.0.0.0/8"},
	}
}

func nodePortService(policy TrafficPolicy) *Service {
	return &Service{
		Namespace: "default",
		Name:      "web",
		Type:      "NodePort",
		ClusterIPs: []string{
			"10.96.0.10",
		},
		Ports: []ServicePort{
			{Name: "http", Protocol: ProtocolTCP, Port: 80, TargetPort: 8080, NodePort: 30080},
		},
		ExternalTrafficPolicy: policy,
		HealthCheckNodePort:   31000,
	}
}

func webSlice(endpoints ...Endpoint) *EndpointSlice {
	return &EndpointSlice{
		ServiceName: "default/web",
		AddressType: "IPv4",
		Ports:       []EndpointPort{{Name: "http", Protocol: ProtocolTCP, Port: 8080}},
		Endpoints:   endpoints,
	}
}

func rsOf(t *Table, vs VSKey) []*RealServer {
	var out []*RealServer
	for _, rs := range t.RealServers {
		if rs.Key.VS == vs {
			out = append(out, rs)
		}
	}
	return out
}

func TestExternalTrafficPolicyLocal(t *testing.T) {
	planner := testPlanner()
	svc := nodePortService(TrafficPolicyLocal)
	slice := webSlice(
		Endpoint{Addresses: []string{"10.1.0.1"}, NodeName: "node-a", Ready: true},
		Endpoint{Addresses: []string{"10.1.0.2"}, NodeName: "node-b", Ready: true},
	)

	table := planner.BuildDesired([]*Service{svc}, []*EndpointSlice{slice})

	extVS := VSKey{Address: "192.168.0.10", Port: 30080, Protocol: ProtocolTCP}
	backends := rsOf(table, extVS)
	if len(backends) != 1 || backends[0].Key.Address != "10.1.0.1" {
		t.Fatalf("Local policy: want only the local endpoint, got %v", backends)
	}
	if backends[0].Masquerade {
		t.Errorf("Local policy must preserve client source (no masquerade)")
	}
	if !backends[0].Local {
		t.Errorf("local endpoint must be flagged Local")
	}

	clusterVS := VSKey{Address: "10.96.0.10", Port: 80, Protocol: ProtocolTCP}
	if got := len(rsOf(table, clusterVS)); got != 2 {
		t.Errorf("ClusterIP VS must see all endpoints, got %d", got)
	}

	if got := table.HealthChecks[31000]; got != 1 {
		t.Errorf("health check count = %d, want 1", got)
	}
	if !table.MasqueradeCIDRs["10.0.0.0/8"] {
		t.Errorf("masquerade set must contain the pod CIDR")
	}
}

func TestExternalTrafficPolicyCluster(t *testing.T) {
	planner := testPlanner()
	svc := nodePortService(TrafficPolicyCluster)
	slice := webSlice(
		Endpoint{Addresses: []string{"10.1.0.1"}, NodeName: "node-a", Ready: true},
		Endpoint{Addresses: []string{"10.1.0.2"}, NodeName: "node-b", Ready: true},
	)

	table := planner.BuildDesired([]*Service{svc}, []*EndpointSlice{slice})

	extVS := VSKey{Address: "192.168.0.10", Port: 30080, Protocol: ProtocolTCP}
	backends := rsOf(table, extVS)
	if len(backends) != 2 {
		t.Fatalf("Cluster policy: want both endpoints, got %v", backends)
	}
	for _, rs := range backends {
		if !rs.Masquerade {
			t.Errorf("Cluster policy: cross-node external traffic must be masqueraded (SNAT), rs=%v", rs.Key)
		}
	}
	if len(table.HealthChecks) != 0 {
		t.Errorf("Cluster policy publishes no health check port, got %v", table.HealthChecks)
	}
}

func TestLocalPolicyNoLocalEndpointsBlackhole(t *testing.T) {
	planner := testPlanner()
	svc := nodePortService(TrafficPolicyLocal)
	slice := webSlice(
		Endpoint{Addresses: []string{"10.1.0.2"}, NodeName: "node-b", Ready: true},
	)

	table := planner.BuildDesired([]*Service{svc}, []*EndpointSlice{slice})

	extVS := VSKey{Address: "192.168.0.10", Port: 30080, Protocol: ProtocolTCP}
	if _, ok := table.VirtualServers[extVS]; !ok {
		t.Fatalf("external VS must still exist (as a blackhole)")
	}
	if got := len(rsOf(table, extVS)); got != 0 {
		t.Errorf("no local endpoints: external VS must have 0 backends, got %d", got)
	}
	hc, ok := table.HealthChecks[31000]
	if !ok || hc != 0 {
		t.Errorf("health check port must be published with 0 healthy endpoints, got %v", table.HealthChecks)
	}
	// ClusterIP traffic is unaffected by the external policy.
	clusterVS := VSKey{Address: "10.96.0.10", Port: 80, Protocol: ProtocolTCP}
	if got := len(rsOf(table, clusterVS)); got != 1 {
		t.Errorf("ClusterIP VS must still have the remote endpoint, got %d", got)
	}
}

func TestDualStackMultiPortMultiProtocol(t *testing.T) {
	planner := testPlanner()
	svc := &Service{
		Namespace:  "default",
		Name:       "multi",
		Type:       "ClusterIP",
		ClusterIPs: []string{"10.96.0.20", "fd00::20"},
		Ports: []ServicePort{
			{Name: "http", Protocol: ProtocolTCP, Port: 80, TargetPort: 8080},
			{Name: "dns", Protocol: ProtocolUDP, Port: 53, TargetPort: 5353},
			{Name: "sig", Protocol: ProtocolSCTP, Port: 9999, TargetPort: 9999},
		},
	}
	slices := []*EndpointSlice{
		{
			ServiceName: "default/multi",
			AddressType: "IPv4",
			Endpoints:   []Endpoint{{Addresses: []string{"10.2.0.1"}, NodeName: "node-a", Ready: true}},
		},
		{
			ServiceName: "default/multi",
			AddressType: "IPv6",
			Endpoints:   []Endpoint{{Addresses: []string{"fd00:1::1"}, NodeName: "node-a", Ready: true}},
		},
	}

	table := planner.BuildDesired([]*Service{svc}, slices)

	if got := len(table.VirtualServers); got != 6 {
		t.Fatalf("want 2 families x 3 ports = 6 VS, got %d", got)
	}
	cases := []struct {
		vs      VSKey
		backend string
		port    int32
	}{
		{VSKey{"10.96.0.20", 80, ProtocolTCP}, "10.2.0.1", 8080},
		{VSKey{"10.96.0.20", 53, ProtocolUDP}, "10.2.0.1", 5353},
		{VSKey{"10.96.0.20", 9999, ProtocolSCTP}, "10.2.0.1", 9999},
		{VSKey{"fd00::20", 80, ProtocolTCP}, "fd00:1::1", 8080},
		{VSKey{"fd00::20", 53, ProtocolUDP}, "fd00:1::1", 5353},
		{VSKey{"fd00::20", 9999, ProtocolSCTP}, "fd00:1::1", 9999},
	}
	for _, tc := range cases {
		backends := rsOf(table, tc.vs)
		if len(backends) != 1 {
			t.Fatalf("VS %v: want exactly 1 backend, got %v", tc.vs, backends)
		}
		if backends[0].Key.Address != tc.backend || backends[0].Key.Port != tc.port {
			t.Errorf("VS %v: backend = %v, want %v:%d", tc.vs, backends[0].Key, tc.backend, tc.port)
		}
	}
	if got := len(table.RealServers); got != 6 {
		t.Errorf("want exactly 6 RS (no cross-family leakage), got %d", got)
	}
}

func TestTerminatingEndpointPlannedWithZeroWeight(t *testing.T) {
	planner := testPlanner()
	svc := nodePortService(TrafficPolicyCluster)
	slice := webSlice(
		Endpoint{Addresses: []string{"10.1.0.1"}, NodeName: "node-a", Ready: true},
		Endpoint{Addresses: []string{"10.1.0.2"}, NodeName: "node-b", Ready: false, Terminating: true},
		Endpoint{Addresses: []string{"10.1.0.3"}, NodeName: "node-b", Ready: false},
	)

	table := planner.BuildDesired([]*Service{svc}, []*EndpointSlice{slice})
	clusterVS := VSKey{Address: "10.96.0.10", Port: 80, Protocol: ProtocolTCP}
	backends := rsOf(table, clusterVS)
	if len(backends) != 2 {
		t.Fatalf("terminating endpoint kept, not-ready endpoint excluded: want 2 RS, got %v", backends)
	}
	weights := map[string]int32{}
	terminating := map[string]bool{}
	for _, rs := range backends {
		weights[rs.Key.Address] = rs.Weight
		terminating[rs.Key.Address] = rs.Terminating
	}
	if weights["10.1.0.1"] != 1 || terminating["10.1.0.1"] {
		t.Errorf("ready endpoint must have weight 1")
	}
	if weights["10.1.0.2"] != 0 || !terminating["10.1.0.2"] {
		t.Errorf("terminating endpoint must have weight 0 and Terminating=true")
	}
}
