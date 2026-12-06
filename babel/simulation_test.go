package babel

import (
	"math/rand"
	"net/netip"
	"testing"
	"time"
)

func TestSeqNoRequestClearsMultiHopStarvation(t *testing.T) {
	prefix := mustPrefix(t, "10.20.0.0/16")
	mesh := newSimMesh(t,
		prefix,
		netip.MustParseAddr("192.0.2.10"),
		netip.MustParseAddr("192.0.2.20"),
		netip.MustParseAddr("192.0.2.30"),
		netip.MustParseAddr("192.0.2.40"),
	)
	source := mesh.router("192.0.2.10")
	alternate := mesh.router("192.0.2.30")
	leaf := mesh.router("192.0.2.40")

	mesh.addLink("192.0.2.10", "192.0.2.20", 300)
	mesh.addLink("192.0.2.10", "192.0.2.30", 800)
	mesh.addLink("192.0.2.20", "192.0.2.40", 300)
	mesh.addLink("192.0.2.30", "192.0.2.40", 300)
	source.Originate(prefix)
	source.SeqNo = 0xffff
	mesh.enqueueAllFrom(source.Address)
	mesh.flush()

	mesh.assertSelected("192.0.2.20", "192.0.2.10")
	mesh.assertSelected("192.0.2.30", "192.0.2.10")
	mesh.assertSelected("192.0.2.40", "192.0.2.20")
	if fd, ok := leaf.Sources.Feasibility(prefix, source.ID); !ok || fd.SeqNo != 0xffff {
		t.Fatalf("leaf source FD = %+v/%v", fd, ok)
	}

	mesh.setLink("192.0.2.20", "192.0.2.40", Infinity)
	mesh.flush()
	mesh.checkNoLoops()
	starved, ok := leaf.Starved[prefix]
	if !ok {
		t.Fatalf("leaf did not enter starvation: %s", mesh.routeString("192.0.2.40"))
	}
	if starved.RouterID != source.ID || starved.SeqNo != 0 {
		t.Fatalf("starvation request = %+v, want source seq 0 after 0xffff wrap", starved)
	}
	actions := leaf.DrainStarvations(mesh.now, netip.Addr{}, nil)
	if len(actions) != 1 {
		t.Fatalf("got %d starvation actions, want 1", len(actions))
	}
	if actions[0].To != alternate.Address {
		t.Fatalf("starvation request sent to %s, want alternate relay %s", actions[0].To, alternate.Address)
	}
	if actions[0].Request.SeqNo != 0 {
		t.Fatalf("requested seqno = %d, want 0", actions[0].Request.SeqNo)
	}

	hop1 := alternate.HandleSeqNoRequest(mesh.now.Add(time.Millisecond), leaf.Address, actions[0].Request)
	if hop1.Forward == nil || hop1.Forward.To != source.Address {
		t.Fatalf("alternate did not forward request to source: %+v", hop1)
	}
	replay := alternate.HandleSeqNoRequest(mesh.now.Add(2*time.Millisecond), leaf.Address, actions[0].Request)
	if !replay.Suppressed || replay.Forward != nil {
		t.Fatalf("replayed request was not suppressed: %+v", replay)
	}

	response := source.HandleSeqNoRequest(mesh.now.Add(3*time.Millisecond), alternate.Address, hop1.Forward.Request)
	if !response.Responded {
		t.Fatal("source did not respond to seqno request")
	}
	if source.SeqNo != 0 {
		t.Fatalf("source seqno = %d, want 0 after wrap", source.SeqNo)
	}
	if len(response.Updates) != 1 || response.Updates[0].SeqNo != 0 {
		t.Fatalf("source response updates = %+v", response.Updates)
	}

	mesh.enqueueAllFrom(source.Address)
	mesh.flush()
	mesh.assertSelected("192.0.2.40", "192.0.2.30")
	mesh.checkNoLoops()
	if _, ok := leaf.Starved[prefix]; ok {
		t.Fatal("leaf remained starved after source response")
	}
	if leaf.Pending.Get(prefix, source.ID) != nil {
		t.Fatal("leaf retained a satisfied pending seqno request")
	}
}

func TestDramaticLinkWeightJitterRemainsLoopFree(t *testing.T) {
	prefix := mustPrefix(t, "10.30.0.0/16")
	mesh := newSimMesh(t,
		prefix,
		netip.MustParseAddr("192.0.2.110"),
		netip.MustParseAddr("192.0.2.120"),
		netip.MustParseAddr("192.0.2.130"),
		netip.MustParseAddr("192.0.2.140"),
	)
	source := mesh.router("192.0.2.110")
	mesh.addLink("192.0.2.110", "192.0.2.120", 256)
	mesh.addLink("192.0.2.110", "192.0.2.130", 700)
	mesh.addLink("192.0.2.120", "192.0.2.140", 400)
	mesh.addLink("192.0.2.130", "192.0.2.140", 500)
	source.Originate(prefix)
	mesh.enqueueAllFrom(source.Address)
	mesh.flush()
	mesh.checkNoLoops()

	changes := []struct {
		a, b string
		cost uint16
	}{
		{"192.0.2.110", "192.0.2.120", 1600},
		{"192.0.2.110", "192.0.2.130", 256},
		{"192.0.2.120", "192.0.2.140", 900},
		{"192.0.2.130", "192.0.2.140", 300},
		{"192.0.2.110", "192.0.2.120", 256},
		{"192.0.2.110", "192.0.2.130", 2400},
		{"192.0.2.130", "192.0.2.140", Infinity},
		{"192.0.2.120", "192.0.2.140", 256},
		{"192.0.2.110", "192.0.2.120", 5000},
		{"192.0.2.130", "192.0.2.140", 256},
		{"192.0.2.110", "192.0.2.130", 300},
		{"192.0.2.110", "192.0.2.120", 256},
	}
	for i, change := range changes {
		mesh.setLink(change.a, change.b, change.cost)
		mesh.checkNoLoops()
		mesh.flush()
		mesh.checkNoLoops()
		if _, ok := source.SelectedRoute(prefix); !ok {
			t.Fatalf("step %d: source lost its local route", i)
		}
		route, _ := source.SelectedRoute(prefix)
		if route.Neighbor.IsValid() {
			t.Fatalf("step %d: local source selected a remote next hop %s", i, route.Neighbor)
		}
	}
}

func TestRandomizedMeshJitterNeverFormsForwardingLoop(t *testing.T) {
	prefix := mustPrefix(t, "10.50.0.0/16")
	mesh := newSimMesh(t,
		prefix,
		netip.MustParseAddr("192.0.2.210"),
		netip.MustParseAddr("192.0.2.220"),
		netip.MustParseAddr("192.0.2.230"),
		netip.MustParseAddr("192.0.2.240"),
		netip.MustParseAddr("192.0.2.250"),
	)
	edges := [][2]string{
		{"192.0.2.210", "192.0.2.220"},
		{"192.0.2.210", "192.0.2.230"},
		{"192.0.2.220", "192.0.2.230"},
		{"192.0.2.220", "192.0.2.240"},
		{"192.0.2.230", "192.0.2.250"},
		{"192.0.2.240", "192.0.2.250"},
	}
	for _, edge := range edges {
		mesh.addLink(edge[0], edge[1], 256)
	}
	source := mesh.router("192.0.2.210")
	source.Originate(prefix)
	mesh.enqueueAllFrom(source.Address)
	mesh.flush()
	mesh.checkNoLoops()

	weights := []uint16{256, 400, 1000, 2500, Infinity, 600, 256}
	rng := rand.New(rand.NewSource(8966))
	for step := 0; step < 80; step++ {
		edge := edges[rng.Intn(len(edges))]
		mesh.setLink(edge[0], edge[1], weights[rng.Intn(len(weights))])
		mesh.checkNoLoops()
		mesh.flush()
		mesh.checkNoLoops()
		if route, ok := source.SelectedRoute(prefix); !ok || route.Neighbor.IsValid() {
			t.Fatalf("step %d corrupted local source route: %+v/%v", step, route, ok)
		}
	}
}
