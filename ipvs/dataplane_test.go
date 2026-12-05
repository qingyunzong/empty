package ipvs

import (
	"strings"
	"testing"
	"time"
)

func manualTable(scheduler string, affinity time.Duration, backends ...*RealServer) (*Table, VSKey) {
	vsKey := VSKey{Address: "10.96.0.1", Port: 80, Protocol: ProtocolTCP}
	tbl := NewTable()
	tbl.VirtualServers[vsKey] = &VirtualServer{Key: vsKey, Scheduler: scheduler, AffinityTimeout: affinity}
	for _, rs := range backends {
		rs.Key.VS = vsKey
		tbl.RealServers[rs.Key] = rs
	}
	return tbl, vsKey
}

func rs(weight int32, addr string) *RealServer {
	return &RealServer{Key: RSKey{Address: addr, Port: 8080}, Weight: weight}
}

func pkt(srcIP string, srcPort uint16) Packet {
	return Packet{Protocol: ProtocolTCP, SrcIP: srcIP, SrcPort: srcPort, DstIP: "10.96.0.1", DstPort: 80}
}

func TestSessionAffinityStickinessTimeoutAndFailover(t *testing.T) {
	tbl, vsKey := manualTable(SchedulerWRR, 60*time.Second, rs(1, "10.1.0.1"), rs(1, "10.1.0.2"))
	dp := NewDataPlane(tbl)
	t0 := testEpoch
	client := "203.0.113.5"

	first := dp.HandlePacket(pkt(client, 40001), t0)
	if !first.Forward {
		t.Fatalf("packet dropped: %v", first)
	}
	pinned := first.Backend

	// New flows from the same client stick to the pinned backend even
	// though WRR alone would alternate.
	for port := uint16(40002); port <= 40005; port++ {
		d := dp.HandlePacket(pkt(client, port), t0)
		if d.Backend != pinned {
			t.Fatalf("affinity broken: port %d went to %s, want %s", port, d.Backend, pinned)
		}
	}
	exp, ok := dp.AffinityExpiry(vsKey, client)
	if !ok || !exp.Equal(t0.Add(60*time.Second)) {
		t.Fatalf("affinity expiry = %v (ok=%v), want %v", exp, ok, t0.Add(60*time.Second))
	}

	// Within the timeout the pinned backend is still used.
	d := dp.HandlePacket(pkt(client, 40006), t0.Add(30*time.Second))
	if d.Backend != pinned {
		t.Fatalf("within timeout: got %s, want pinned %s", d.Backend, pinned)
	}

	// After the timeout the entry is re-created with a fresh expiry.
	t1 := t0.Add(61 * time.Second)
	dp.HandlePacket(pkt(client, 40007), t1)
	exp, ok = dp.AffinityExpiry(vsKey, client)
	if !ok || !exp.Equal(t1.Add(60*time.Second)) {
		t.Fatalf("post-timeout expiry = %v (ok=%v), want %v", exp, ok, t1.Add(60*time.Second))
	}

	// Failover: the pinned backend turns unhealthy (weight 0,
	// terminating); new flows of the client must be re-selected to the
	// remaining healthy backend, while the established flow survives.
	// Close every flow except 40001 so exactly one remains pinned.
	for port := uint16(40002); port <= 40007; port++ {
		dp.CloseFlow(flowKeyOf(pkt(client, port)))
	}
	pinnedKey := rsKeyByBackend(t, tbl, pinned)
	tbl.RealServers[pinnedKey].Weight = 0
	tbl.RealServers[pinnedKey].Terminating = true

	d = dp.HandlePacket(pkt(client, 40001), t1) // established flow
	if !d.Forward || d.Backend != pinned {
		t.Fatalf("established flow must survive termination, got %+v", d)
	}
	d = dp.HandlePacket(pkt(client, 40008), t1) // new flow, same client
	if !d.Forward || d.Backend == pinned {
		t.Fatalf("unhealthy pinned backend must trigger failover, got %+v", d)
	}
	if got := dp.ActiveConns(pinnedKey); got != 1 {
		t.Fatalf("terminating backend keeps its established conn: active=%d, want 1", got)
	}
}

func rsKeyByBackend(t *testing.T, tbl *Table, backend string) RSKey {
	t.Helper()
	host, _, found := strings.Cut(backend, ":")
	if !found {
		host = backend
	}
	for k := range tbl.RealServers {
		if k.Address == strings.Trim(host, "[]") {
			return k
		}
	}
	t.Fatalf("no RS for backend %s", backend)
	return RSKey{}
}

func TestSmoothWRRDistribution(t *testing.T) {
	tbl, _ := manualTable(SchedulerWRR, 0, rs(3, "10.1.0.1"), rs(1, "10.1.0.2"))
	dp := NewDataPlane(tbl)

	counts := map[string]int{}
	for port := uint16(1); port <= 8; port++ {
		d := dp.HandlePacket(pkt("203.0.113.9", 50000+port), testEpoch)
		if !d.Forward {
			t.Fatalf("dropped: %v", d)
		}
		counts[d.Backend]++
	}
	if counts["10.1.0.1:8080"] != 6 || counts["10.1.0.2:8080"] != 2 {
		t.Fatalf("WRR 3:1 over 8 flows must split 6/2, got %v", counts)
	}
}

func TestLeastConnectionsScheduling(t *testing.T) {
	tbl, _ := manualTable(SchedulerLC, 0, rs(1, "10.1.0.1"), rs(1, "10.1.0.2"))
	dp := NewDataPlane(tbl)

	var flows []FlowKey
	counts := map[string]int{}
	for port := uint16(1); port <= 4; port++ {
		p := pkt("203.0.113.9", 60000+port)
		d := dp.HandlePacket(p, testEpoch)
		counts[d.Backend]++
		flows = append(flows, flowKeyOf(p))
	}
	if counts["10.1.0.1:8080"] != 2 || counts["10.1.0.2:8080"] != 2 {
		t.Fatalf("LC must balance 4 flows 2/2, got %v", counts)
	}

	// Closing one flow makes its backend the least loaded again.
	backend, _ := dp.FlowBackend(flows[0])
	dp.CloseFlow(flows[0])
	d := dp.HandlePacket(pkt("203.0.113.9", 60010), testEpoch)
	if d.Backend != endpointString(backend) {
		t.Fatalf("LC must pick the freed backend %v, got %v", backend, d.Backend)
	}
}

func TestBlackholeAndMissingVS(t *testing.T) {
	tbl, _ := manualTable(SchedulerRR, 0) // VS without any RS
	dp := NewDataPlane(tbl)

	if d := dp.HandlePacket(pkt("203.0.113.1", 1234), testEpoch); d.Forward || d.Reason != "no-eligible-backend" {
		t.Fatalf("VS without backends must blackhole, got %+v", d)
	}
	p := pkt("203.0.113.1", 1234)
	p.DstPort = 9999
	if d := dp.HandlePacket(p, testEpoch); d.Forward || d.Reason != "no-virtual-server" {
		t.Fatalf("unknown destination must be dropped, got %+v", d)
	}
}

func TestGracefulTerminationKeepsLongConnections(t *testing.T) {
	planner := &Planner{NodeName: "node-a"}
	grace := 30 * time.Second
	svc := &Service{
		Namespace:  "default",
		Name:       "web",
		Type:       "ClusterIP",
		ClusterIPs: []string{"10.96.0.1"},
		Ports:      []ServicePort{{Name: "http", Protocol: ProtocolTCP, Port: 80, TargetPort: 8080}},
	}
	mkSlice := func(termA bool) *EndpointSlice {
		a := Endpoint{Addresses: []string{"10.1.0.1"}, NodeName: "node-a", Ready: true}
		if termA {
			a.Ready = false
			a.Terminating = true
		}
		return &EndpointSlice{
			ServiceName: "default/web",
			AddressType: "IPv4",
			Endpoints: []Endpoint{
				a,
				{Addresses: []string{"10.1.0.2"}, NodeName: "node-a", Ready: true},
			},
		}
	}

	dp := NewDataPlane(NewTable())
	t0 := testEpoch
	dp.Reconcile(planner.BuildDesired([]*Service{svc}, []*EndpointSlice{mkSlice(false)}), t0, grace)

	// Open a long-lived flow and pin it to endpoint A by draining B.
	p := pkt("203.0.113.7", 4321)
	d := dp.HandlePacket(p, t0)
	if !d.Forward {
		t.Fatalf("dropped: %v", d)
	}
	vsKey := VSKey{Address: "10.96.0.1", Port: 80, Protocol: ProtocolTCP}
	chosenKey := rsKeyByBackend(t, dp.Table, d.Backend)
	other := "10.1.0.1"
	if strings.HasPrefix(d.Backend, "10.1.0.1") {
		other = "10.1.0.2"
	}

	// Mark the chosen endpoint Terminating in the control plane.
	slice := mkSlice(false)
	for i := range slice.Endpoints {
		if slice.Endpoints[i].Addresses[0] == chosenKey.Address {
			slice.Endpoints[i].Ready = false
			slice.Endpoints[i].Terminating = true
		}
	}
	t1 := t0.Add(time.Second)
	ops := dp.Reconcile(planner.BuildDesired([]*Service{svc}, []*EndpointSlice{slice}), t1, grace)
	counts := countOps(ops)
	if counts[OpUpdateRS] != 1 || counts[OpDelRS] != 0 {
		t.Fatalf("termination must emit exactly one UpdateRS and no DelRS, got %v", ops)
	}
	if got := dp.Table.RealServers[chosenKey].Weight; got != 0 {
		t.Fatalf("terminating backend weight = %d, want 0", got)
	}

	// The established long connection is still forwarded to it.
	if d := dp.HandlePacket(p, t1); !d.Forward || d.Backend != endpointString(chosenKey) {
		t.Fatalf("long connection must survive termination, got %+v", d)
	}
	// New connections go to the healthy endpoint only.
	d = dp.HandlePacket(pkt("203.0.113.8", 4322), t1)
	if !d.Forward || !strings.HasPrefix(d.Backend, other) {
		t.Fatalf("new flow must avoid the draining backend, got %+v (want %s)", d, other)
	}

	// Endpoint object disappears; while the flow is active the RS stays.
	slice.Endpoints = slice.Endpoints[:0]
	slice.Endpoints = append(slice.Endpoints,
		Endpoint{Addresses: []string{other}, NodeName: "node-a", Ready: true})
	t2 := t1.Add(time.Second)
	if ops := dp.Reconcile(planner.BuildDesired([]*Service{svc}, []*EndpointSlice{slice}), t2, grace); countOps(ops)[OpDelRS] != 0 {
		t.Fatalf("RS with active conns must not be deleted, got %v", ops)
	}

	// The long connection closes -> next reconcile deletes the RS.
	dp.CloseFlow(flowKeyOf(p))
	t3 := t2.Add(time.Second)
	ops = dp.Reconcile(planner.BuildDesired([]*Service{svc}, []*EndpointSlice{slice}), t3, grace)
	if countOps(ops)[OpDelRS] != 1 {
		t.Fatalf("drained RS must be deleted, got %v", ops)
	}
	if _, ok := dp.Table.RealServers[chosenKey]; ok {
		t.Fatalf("RS %v must be gone after drain", chosenKey)
	}
	if got := len(dp.Table.VirtualServers); got != 1 || dp.Table.VirtualServers[vsKey] == nil {
		t.Fatalf("VS must remain, got %v", dp.Table.VirtualServers)
	}
}
