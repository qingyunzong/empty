package mcsfed_test

import (
	"fmt"
	"reflect"
	"strings"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-dc2bd3ebab/mcsfed"
)

var testNow = time.Date(2026, 12, 8, 12, 0, 0, 0, time.UTC)

func at(hour, minute int) time.Time {
	return time.Date(2026, 12, 8, hour, minute, 0, 0, time.UTC)
}

func key(ns, svc string) mcsfed.Key { return mcsfed.Key{Namespace: ns, Name: svc} }

func clusterExport(clusterID string, created time.Time) mcsfed.ServiceExport {
	return mcsfed.ServiceExport{
		Namespace:         "pay",
		Name:              "checkout",
		ClusterID:         clusterID,
		CreationTimestamp: created,
		Type:              mcsfed.ServiceTypeClusterSetIP,
		SessionAffinity:   mcsfed.SessionAffinityNone,
		Ports: []mcsfed.Port{{
			Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP, AppProtocol: "http",
		}},
	}
}

func aggregateOrFail(t *testing.T, k mcsfed.Key, exports ...mcsfed.ServiceExport) *mcsfed.Result {
	t.Helper()
	res, err := mcsfed.Aggregate(k, exports, mcsfed.WithObservedAt(testNow))
	if err != nil {
		t.Fatalf("Aggregate returned unexpected error: %v", err)
	}
	return res
}

func findResolvedPort(t *testing.T, ports []mcsfed.ResolvedPort, port int32, proto mcsfed.Protocol) *mcsfed.ResolvedPort {
	t.Helper()
	for i := range ports {
		if ports[i].Port == port && ports[i].Protocol == proto {
			return &ports[i]
		}
	}
	t.Fatalf("resolved port %d/%s not found in %+v", port, proto, ports)
	return nil
}

func conditionReasons(conds []mcsfed.ConflictCondition) map[mcsfed.ConflictReason]int {
	out := make(map[mcsfed.ConflictReason]int)
	for _, cond := range conds {
		out[cond.Reason]++
	}
	return out
}

func findCondition(conds []mcsfed.ConflictCondition, reason mcsfed.ConflictReason, port int32) *mcsfed.ConflictCondition {
	for i := range conds {
		if conds[i].Reason == reason && conds[i].Port == port {
			return &conds[i]
		}
	}
	return nil
}

func topologyCluster(t *testing.T, view *mcsfed.TopologyView, clusterID string) *mcsfed.ClusterTopology {
	t.Helper()
	if view == nil {
		t.Fatal("nil topology view")
	}
	for i := range view.Clusters {
		if view.Clusters[i].ClusterID == clusterID {
			return &view.Clusters[i]
		}
	}
	t.Fatalf("topology cluster %q not found in %+v", clusterID, view.Clusters)
	return nil
}

func hasDNSRecord(records []mcsfed.DNSRecord, fqdn, ip string) bool {
	for _, record := range records {
		if record.FQDN == fqdn && record.IP == ip {
			return true
		}
	}
	return false
}

// TestElectionTimestampTieBreak covers the oldest-timestamp rule and the
// clusterID lexicographic tie-break, plus input-order independence.
func TestElectionTimestampTieBreak(t *testing.T) {
	k := key("pay", "checkout")
	tied := at(9, 0)

	// Equal creationTimestamp: lexicographically smaller clusterID wins,
	// regardless of the order declarations are passed in.
	res := aggregateOrFail(t, k,
		clusterExport("cluster-b", tied),
		clusterExport("cluster-a", tied),
	)
	if res.WinnerCluster != "cluster-a" {
		t.Fatalf("tie-break winner = %q, want cluster-a", res.WinnerCluster)
	}
	if res.Election[0].ClusterID != "cluster-a" || res.Election[0].Rank != 1 {
		t.Fatalf("unexpected first rank: %+v", res.Election[0])
	}
	if res.Election[0].DecisiveRule != mcsfed.RuleClusterID {
		t.Fatalf("tie group decisive rule = %q, want %q", res.Election[0].DecisiveRule, mcsfed.RuleClusterID)
	}
	if res.Election[1].ClusterID != "cluster-b" || res.Election[1].DecisiveRule != mcsfed.RuleClusterID {
		t.Fatalf("unexpected second rank: %+v", res.Election[1])
	}

	// Older timestamp wins even when its clusterID is lexicographically larger.
	resOldest := aggregateOrFail(t, k,
		clusterExport("cluster-a", at(10, 0)),
		clusterExport("cluster-b", at(8, 0)),
	)
	if resOldest.WinnerCluster != "cluster-b" {
		t.Fatalf("oldest-timestamp winner = %q, want cluster-b", resOldest.WinnerCluster)
	}
	if resOldest.Election[0].DecisiveRule != mcsfed.RuleCreationTimestamp {
		t.Fatalf("timestamp rule = %q, want %q", resOldest.Election[0].DecisiveRule, mcsfed.RuleCreationTimestamp)
	}

	// Every losing export receives a structured Conflict condition.
	loserConds := res.Conditions["cluster-b"]
	if len(loserConds) == 0 {
		t.Fatal("losing export cluster-b has no Conflict condition")
	}
	for _, cond := range loserConds {
		if cond.Type != mcsfed.ConditionConflictType || cond.Status != mcsfed.ConditionTrue {
			t.Fatalf("unexpected condition: %+v", cond)
		}
		if cond.Fingerprint == "" {
			t.Fatal("condition fingerprint must be populated")
		}
	}

	// Permuting the input slice must produce a deeply identical result.
	r1 := aggregateOrFail(t, k,
		clusterExport("cluster-a", tied),
		clusterExport("cluster-b", tied),
	)
	r2 := aggregateOrFail(t, k,
		clusterExport("cluster-b", tied),
		clusterExport("cluster-a", tied),
	)
	if !reflect.DeepEqual(r1, r2) {
		t.Fatal("aggregation result depends on input slice order")
	}
}

// TestMultiPortPartialConflict exercises a shared port with name/appProtocol
// divergence, an extra compatible port, a same-port/different-protocol key,
// session-affinity divergence and the compatible-port union.
func TestMultiPortPartialConflict(t *testing.T) {
	k := key("shop", "cart")

	winner := mcsfed.ServiceExport{
		Namespace:         k.Namespace,
		Name:              k.Name,
		ClusterID:         "cluster-a",
		CreationTimestamp: at(10, 0),
		Type:              mcsfed.ServiceTypeClusterSetIP,
		SessionAffinity:   mcsfed.SessionAffinityClientIP,
		Ports: []mcsfed.Port{
			{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP, AppProtocol: "http"},
			{Name: "https", Port: 443, Protocol: mcsfed.ProtocolTCP, AppProtocol: "https"},
			{Name: "dns", Port: 53, Protocol: mcsfed.ProtocolUDP},
		},
	}
	loser := mcsfed.ServiceExport{
		Namespace:         k.Namespace,
		Name:              k.Name,
		ClusterID:         "cluster-b",
		CreationTimestamp: at(11, 0),
		Type:              mcsfed.ServiceTypeClusterSetIP,
		SessionAffinity:   mcsfed.SessionAffinityNone,
		Ports: []mcsfed.Port{
			{Name: "http-alt", Port: 80, Protocol: mcsfed.ProtocolTCP, AppProtocol: "grpc"},
			{Name: "metrics", Port: 8080, Protocol: mcsfed.ProtocolTCP},
			{Name: "dns-tcp", Port: 53, Protocol: mcsfed.ProtocolTCP},
		},
	}

	res := aggregateOrFail(t, k, loser, winner)

	if res.WinnerCluster != "cluster-a" {
		t.Fatalf("winner = %q, want cluster-a", res.WinnerCluster)
	}

	// Union keeps all five (port, protocol) identities in deterministic order.
	gotKeys := make([]string, 0, len(res.Spec.Ports))
	for _, port := range res.Spec.Ports {
		gotKeys = append(gotKeys, port.IdentityKey)
	}
	wantKeys := []string{"53/TCP", "53/UDP", "80/TCP", "443/TCP", "8080/TCP"}
	if !reflect.DeepEqual(gotKeys, wantKeys) {
		t.Fatalf("resolved port keys = %v, want %v", gotKeys, wantKeys)
	}

	// Winner attributes adjudicate the contested 80/TCP port.
	httpPort := findResolvedPort(t, res.Spec.Ports, 80, mcsfed.ProtocolTCP)
	if httpPort.Name != "http" || httpPort.AppProtocol != "http" {
		t.Fatalf("80/TCP adjudicated attrs = name %q appProtocol %q, want http/http",
			httpPort.Name, httpPort.AppProtocol)
	}
	if !reflect.DeepEqual(httpPort.SourceClusterIDs, []string{"cluster-a", "cluster-b"}) {
		t.Fatalf("80/TCP sources = %v, want [cluster-a cluster-b]", httpPort.SourceClusterIDs)
	}

	// Compatible-only additions from the loser survive the merge.
	metrics := findResolvedPort(t, res.Spec.Ports, 8080, mcsfed.ProtocolTCP)
	if metrics.Name != "metrics" || !reflect.DeepEqual(metrics.SourceClusterIDs, []string{"cluster-b"}) {
		t.Fatalf("8080/TCP union port wrong: %+v", metrics)
	}
	dnsTCP := findResolvedPort(t, res.Spec.Ports, 53, mcsfed.ProtocolTCP)
	if dnsTCP.Name != "dns-tcp" {
		t.Fatalf("same-port/different-protocol 53/TCP should be a separate union key, got %+v", dnsTCP)
	}
	findResolvedPort(t, res.Spec.Ports, 53, mcsfed.ProtocolUDP)
	findResolvedPort(t, res.Spec.Ports, 443, mcsfed.ProtocolTCP)

	// Structured conflict conditions on the losing export.
	loserConds := res.Conditions["cluster-b"]
	reasons := conditionReasons(loserConds)
	for _, reason := range []mcsfed.ConflictReason{
		mcsfed.ReasonPortNameMismatch,
		mcsfed.ReasonPortAppProtocolMismatch,
		mcsfed.ReasonSessionAffinityMismatch,
	} {
		if reasons[reason] == 0 {
			t.Errorf("cluster-b missing condition reason %s (have %v)", reason, reasons)
		}
	}
	if reasons[mcsfed.ReasonServiceTypeMismatch] != 0 {
		t.Errorf("same service type must not produce type conflict, got %v", reasons)
	}

	nameCond := findCondition(loserConds, mcsfed.ReasonPortNameMismatch, 80)
	if nameCond == nil {
		t.Fatal("missing PortNameMismatch condition for port 80")
	}
	if nameCond.Expected != "http" || nameCond.Actual != "http-alt" || nameCond.Winner != "cluster-a" {
		t.Fatalf("port name condition comparison wrong: %+v", nameCond)
	}
	appCond := findCondition(loserConds, mcsfed.ReasonPortAppProtocolMismatch, 80)
	if appCond == nil || appCond.Expected != "http" || appCond.Actual != "grpc" {
		t.Fatalf("appProtocol condition wrong: %+v", appCond)
	}
	affinityCond := findCondition(loserConds, mcsfed.ReasonSessionAffinityMismatch, 0)
	if affinityCond == nil || affinityCond.Expected != string(mcsfed.SessionAffinityClientIP) ||
		affinityCond.Actual != string(mcsfed.SessionAffinityNone) {
		t.Fatalf("session affinity condition wrong: %+v", affinityCond)
	}

	// The clean winner carries no conflict conditions; the synthetic import
	// mirrors the adjudicated spec and the full union.
	if len(res.Conditions["cluster-a"]) != 0 {
		t.Fatalf("winner cluster-a should have no conditions, got %+v", res.Conditions["cluster-a"])
	}
	if res.Import == nil || res.Import.Kind != "ServiceImport" ||
		res.Import.APIVersion != "multicluster.x-k8s.io/v1alpha1" {
		t.Fatalf("synthetic ServiceImport metadata wrong: %+v", res.Import)
	}
	if res.Import.Spec.Type != mcsfed.ServiceTypeClusterSetIP ||
		res.Import.Spec.SessionAffinity != mcsfed.SessionAffinityClientIP ||
		len(res.Import.Spec.Ports) != 5 {
		t.Fatalf("ServiceImport spec does not mirror resolved view: %+v", res.Import.Spec)
	}
	if len(res.Import.Status.Clusters) != 2 || res.Import.Status.Clusters[0].Name != "cluster-a" {
		t.Fatalf("ServiceImport status clusters wrong: %+v", res.Import.Status.Clusters)
	}
}

// TestWinnerWithdrawalReelection verifies that removing the original winner
// triggers a fresh deterministic election and recomputes conditions/import
// with zero attribute or endpoint residue from the withdrawn cluster.
func TestWinnerWithdrawalReelection(t *testing.T) {
	clockNow := testNow
	fed := mcsfed.NewFederation(
		mcsfed.WithClock(func() time.Time { return clockNow }),
		mcsfed.WithHeartbeatTTL(time.Hour),
	)
	k := key("svc", "db")

	originalWinner := mcsfed.ServiceExport{
		Namespace: k.Namespace, Name: k.Name, ClusterID: "cluster-a",
		CreationTimestamp: at(9, 0), LastHeartbeat: testNow,
		Type: mcsfed.ServiceTypeClusterSetIP, SessionAffinity: mcsfed.SessionAffinityClientIP,
		Ports: []mcsfed.Port{{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP, AppProtocol: "http"}},
		Endpoints: []mcsfed.Endpoint{
			{ClusterID: "cluster-a", Hostname: "a-0", IP: "10.0.0.1", Ready: true, Weight: 10},
		},
	}
	nextWinner := mcsfed.ServiceExport{
		Namespace: k.Namespace, Name: k.Name, ClusterID: "cluster-b",
		CreationTimestamp: at(10, 0), LastHeartbeat: testNow,
		Type: mcsfed.ServiceTypeHeadless, SessionAffinity: mcsfed.SessionAffinityNone,
		Ports: []mcsfed.Port{{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP, AppProtocol: "http"}},
		Endpoints: []mcsfed.Endpoint{
			{ClusterID: "cluster-b", Hostname: "b-0", IP: "10.1.0.1", Ready: true, Weight: 4},
		},
	}
	third := mcsfed.ServiceExport{
		Namespace: k.Namespace, Name: k.Name, ClusterID: "cluster-c",
		CreationTimestamp: at(10, 0), LastHeartbeat: testNow,
		Type: mcsfed.ServiceTypeClusterSetIP, SessionAffinity: mcsfed.SessionAffinityNone,
		Ports: []mcsfed.Port{{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP, AppProtocol: "http"}},
		Endpoints: []mcsfed.Endpoint{
			{ClusterID: "cluster-c", Hostname: "c-0", IP: "10.2.0.1", Ready: true, Weight: 2},
		},
	}

	if _, err := fed.Apply(originalWinner); err != nil {
		t.Fatal(err)
	}
	if _, err := fed.Apply(third); err != nil {
		t.Fatal(err)
	}
	r0, err := fed.Apply(nextWinner)
	if err != nil {
		t.Fatal(err)
	}
	if r0.WinnerCluster != "cluster-a" || r0.Spec.Type != mcsfed.ServiceTypeClusterSetIP {
		t.Fatalf("initial election wrong: winner=%q type=%s", r0.WinnerCluster, r0.Spec.Type)
	}
	if r0.Topology.TotalWeight != 16 || r0.Topology.CheckConservation() != nil {
		t.Fatalf("initial topology weights wrong: %+v", r0.Topology)
	}

	// Withdraw the original oldest winner: re-election among b/c tie at the
	// same timestamp falls back to clusterID, so cluster-b (Headless) wins.
	r1, removed, err := fed.Remove(k, "cluster-a")
	if err != nil || !removed {
		t.Fatalf("Remove cluster-a: removed=%v err=%v", removed, err)
	}
	if r1.WinnerCluster != "cluster-b" {
		t.Fatalf("post-withdrawal winner = %q, want cluster-b", r1.WinnerCluster)
	}
	if r1.Election[0].ClusterID != "cluster-b" || r1.Election[0].DecisiveRule != mcsfed.RuleClusterID {
		t.Fatalf("re-election ranking wrong: %+v", r1.Election)
	}
	if r1.Spec.Type != mcsfed.ServiceTypeHeadless {
		t.Fatalf("resolved type after re-election = %s, want Headless (old ClusterSetIP residue)", r1.Spec.Type)
	}
	if r1.Spec.SessionAffinity != mcsfed.SessionAffinityNone {
		t.Fatalf("affinity after re-election = %s, want None (old ClientIP residue)", r1.Spec.SessionAffinity)
	}
	if r1.Import.Spec.Type != mcsfed.ServiceTypeHeadless {
		t.Fatalf("synthetic import type not recomputed: %s", r1.Import.Spec.Type)
	}

	// Zero residue of the withdrawn cluster across every output surface.
	for _, rank := range r1.Election {
		if rank.ClusterID == "cluster-a" {
			t.Fatal("withdrawn cluster-a still present in election")
		}
	}
	for _, clusterID := range r1.MemberClusters {
		if clusterID == "cluster-a" {
			t.Fatal("withdrawn cluster-a still present in member clusters")
		}
	}
	if _, ok := r1.Conditions["cluster-a"]; ok {
		t.Fatal("conditions map still contains withdrawn cluster-a")
	}
	for _, ep := range r1.Endpoints {
		if ep.ClusterID == "cluster-a" || ep.IP == "10.0.0.1" {
			t.Fatalf("withdrawn cluster-a endpoint residue: %+v", ep)
		}
	}
	for _, record := range r1.DNSRecords {
		if strings.Contains(record.FQDN, "cluster-a") || record.IP == "10.0.0.1" {
			t.Fatalf("withdrawn cluster-a DNS residue: %+v", record)
		}
	}
	if tc := topologyCluster(t, r1.Topology, "cluster-b"); tc.Weight != 4 || tc.EndpointCount != 1 {
		t.Fatalf("cluster-b topology wrong: %+v", tc)
	}
	if r1.Topology.TotalWeight != 6 || r1.Topology.CheckConservation() != nil {
		t.Fatalf("post-withdrawal topology conservation broken: %+v", r1.Topology)
	}

	// The remaining loser cluster-c now carries a fresh type conflict against
	// the Headless winner; stale conditions from the previous election are gone.
	cConds := r1.Conditions["cluster-c"]
	if findCondition(cConds, mcsfed.ReasonServiceTypeMismatch, 0) == nil {
		t.Fatalf("cluster-c must have ServiceTypeMismatch after re-election: %+v", cConds)
	}
	for _, cond := range cConds {
		if cond.Expected != string(mcsfed.ServiceTypeHeadless) {
			t.Fatalf("recomputed conflict expected value stale: %+v", cond)
		}
	}

	// Headless fusion emits records for both remaining clusters with the
	// exact clusterset naming pattern.
	if len(r1.DNSRecords) != 2 {
		t.Fatalf("DNS records = %d, want 2: %+v", len(r1.DNSRecords), r1.DNSRecords)
	}
	wantB := "b-0.cluster-b.db.svc.svc.clusterset.local"
	if !hasDNSRecord(r1.DNSRecords, wantB, "10.1.0.1") {
		t.Fatalf("missing expected record %s/10.1.0.1 in %+v", wantB, r1.DNSRecords)
	}

	// Withdraw the new winner too: cluster-c (ClusterSetIP) wins alone and the
	// Headless DNS view disappears with zero residue.
	r2, removed, err := fed.Remove(k, "cluster-b")
	if err != nil || !removed {
		t.Fatalf("Remove cluster-b: removed=%v err=%v", removed, err)
	}
	if r2.WinnerCluster != "cluster-c" || r2.Spec.Type != mcsfed.ServiceTypeClusterSetIP {
		t.Fatalf("second re-election wrong: winner=%q type=%s", r2.WinnerCluster, r2.Spec.Type)
	}
	if len(r2.DNSRecords) != 0 || len(r2.Endpoints) != 1 || r2.Endpoints[0].ClusterID != "cluster-c" {
		t.Fatalf("residue after second withdrawal: dns=%+v endpoints=%+v", r2.DNSRecords, r2.Endpoints)
	}
	if _, ok := r2.Conditions["cluster-b"]; ok {
		t.Fatal("conditions still contain withdrawn cluster-b")
	}

	// Removing the last export deletes the key and yields a nil result.
	r3, removed, err := fed.Remove(k, "cluster-c")
	if err != nil || !removed || r3 != nil {
		t.Fatalf("Remove last cluster: result=%v removed=%v err=%v", r3, removed, err)
	}
	if fed.Result(k) != nil || len(fed.Keys()) != 0 {
		t.Fatalf("registry should be empty, keys=%v", fed.Keys())
	}

	// Removing an unknown cluster is a non-error no-op reporting removed=false.
	_, removed, err = fed.Remove(k, "ghost")
	if err != nil || removed {
		t.Fatalf("remove unknown cluster: removed=%v err=%v", removed, err)
	}
}

// TestHeartbeatExpiryReelection covers the liveness-expiry branch of contract 2.
func TestHeartbeatExpiryReelection(t *testing.T) {
	fed := mcsfed.NewFederation(mcsfed.WithHeartbeatTTL(time.Minute))
	k := key("hb", "echo")

	stale := mcsfed.ServiceExport{
		Namespace: k.Namespace, Name: k.Name, ClusterID: "cluster-a",
		CreationTimestamp: at(8, 0), LastHeartbeat: testNow.Add(-2 * time.Minute),
		Type:  mcsfed.ServiceTypeClusterSetIP,
		Ports: []mcsfed.Port{{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP}},
	}
	fresh := mcsfed.ServiceExport{
		Namespace: k.Namespace, Name: k.Name, ClusterID: "cluster-b",
		CreationTimestamp: at(9, 0), LastHeartbeat: testNow.Add(-10 * time.Second),
		Type:  mcsfed.ServiceTypeClusterSetIP,
		Ports: []mcsfed.Port{{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP}},
	}
	if _, err := fed.Apply(stale); err != nil {
		t.Fatal(err)
	}
	if _, err := fed.Apply(fresh); err != nil {
		t.Fatal(err)
	}

	reports := fed.ExpireStale(testNow)
	if len(reports) != 1 {
		t.Fatalf("expiry reports = %d, want 1: %+v", len(reports), reports)
	}
	report := reports[0]
	if report.Key != k || !reflect.DeepEqual(report.RemovedClusters, []string{"cluster-a"}) {
		t.Fatalf("unexpected expiry report: %+v", report)
	}
	if report.Result == nil || report.Result.WinnerCluster != "cluster-b" {
		t.Fatalf("post-expiry re-election wrong: %+v", report.Result)
	}
	if got := fed.Result(k); got == nil || got.WinnerCluster != "cluster-b" {
		t.Fatalf("cached result after expiry wrong: %+v", got)
	}
	if len(fed.Exports(k)) != 1 || fed.Exports(k)[0].ClusterID != "cluster-b" {
		t.Fatal("stale export still stored after expiry")
	}

	// A second sweep finds nothing stale.
	if again := fed.ExpireStale(testNow); len(again) != 0 {
		t.Fatalf("second expiry sweep should be a no-op, got %+v", again)
	}
}

// TestHeadlessHostnameCollision covers (clusterID, hostname) uniqueness for
// clusterset DNS records, cross-cluster same-hostname tolerance and integer
// weight conservation.
func TestHeadlessHostnameCollision(t *testing.T) {
	k := key("ns1", "web")

	clusterA := mcsfed.ServiceExport{
		Namespace: k.Namespace, Name: k.Name, ClusterID: "cluster-a",
		CreationTimestamp: at(9, 0),
		Type:              mcsfed.ServiceTypeHeadless,
		SessionAffinity:   mcsfed.SessionAffinityNone,
		Ports:             []mcsfed.Port{{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP, AppProtocol: "http"}},
		Endpoints: []mcsfed.Endpoint{
			{ClusterID: "cluster-a", Hostname: "web-0", IP: "10.1.0.1", Ready: true, Weight: 5},
			{ClusterID: "cluster-a", Hostname: "web-1", IP: "10.1.0.2", Ready: true, Weight: 5},
			// Duplicate (cluster-a, web-0) with a different address: collision.
			{ClusterID: "cluster-a", Hostname: "web-0", IP: "10.1.0.99", Ready: true, Weight: 2},
			// Not-ready endpoint must be excluded from the fused view.
			{ClusterID: "cluster-a", Hostname: "web-down", IP: "10.1.0.7", Ready: false, Weight: 99},
		},
	}
	clusterB := mcsfed.ServiceExport{
		Namespace: k.Namespace, Name: k.Name, ClusterID: "cluster-b",
		CreationTimestamp: at(10, 0),
		Type:              mcsfed.ServiceTypeHeadless,
		SessionAffinity:   mcsfed.SessionAffinityNone,
		Ports:             []mcsfed.Port{{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP, AppProtocol: "http"}},
		Endpoints: []mcsfed.Endpoint{
			// Same hostname as a cluster-a pod but different clusterID:
			// distinct FQDN, must NOT be flagged.
			{ClusterID: "cluster-b", Hostname: "web-0", IP: "10.2.0.1", Ready: true, Weight: 3},
		},
	}

	res := aggregateOrFail(t, k, clusterB, clusterA)

	if len(res.Collisions) != 1 {
		t.Fatalf("collisions = %d, want 1: %+v", len(res.Collisions), res.Collisions)
	}
	collision := res.Collisions[0]
	wantFQDN := "web-0.cluster-a.web.ns1.svc.clusterset.local"
	if collision.ClusterID != "cluster-a" || collision.Hostname != "web-0" || collision.DNSName != wantFQDN {
		t.Fatalf("collision identity wrong: %+v", collision)
	}
	if len(collision.Records) != 2 {
		t.Fatalf("collision records = %d, want 2: %+v", len(collision.Records), collision.Records)
	}
	collisionIPs := map[string]bool{}
	for _, record := range collision.Records {
		collisionIPs[record.IP] = true
	}
	if !collisionIPs["10.1.0.1"] || !collisionIPs["10.1.0.99"] {
		t.Fatalf("collision record IPs wrong: %+v", collision.Records)
	}

	condsA := res.Conditions["cluster-a"]
	collisionCond := findCondition(condsA, mcsfed.ReasonHeadlessHostnameCollision, 0)
	if collisionCond == nil {
		t.Fatalf("cluster-a missing HeadlessHostnameCollision condition: %+v", condsA)
	}
	if collisionCond.Expected != "unique (clusterID, hostname)" {
		t.Fatalf("collision condition expected field wrong: %q", collisionCond.Expected)
	}
	// cluster-b is a compatible loser and still gets its ElectionLost condition.
	if len(res.Conditions["cluster-b"]) == 0 {
		t.Fatal("compatible losing cluster-b must still receive a Conflict condition")
	}
	if findCondition(res.Conditions["cluster-b"], mcsfed.ReasonElectionLost, 0) == nil {
		t.Fatalf("cluster-b should receive ElectionLost: %+v", res.Conditions["cluster-b"])
	}

	// Four ready endpoints produce four DNS records; the cross-cluster same
	// hostname yields a distinct cluster-b FQDN.
	if len(res.DNSRecords) != 4 {
		t.Fatalf("DNS records = %d, want 4: %+v", len(res.DNSRecords), res.DNSRecords)
	}
	if !hasDNSRecord(res.DNSRecords, wantFQDN, "10.1.0.1") ||
		!hasDNSRecord(res.DNSRecords, wantFQDN, "10.1.0.99") {
		t.Fatalf("colliding FQDN records not both present: %+v", res.DNSRecords)
	}
	wantBFQDN := "web-0.cluster-b.web.ns1.svc.clusterset.local"
	if !hasDNSRecord(res.DNSRecords, wantBFQDN, "10.2.0.1") {
		t.Fatalf("cross-cluster same-hostname record missing: %+v", res.DNSRecords)
	}
	if got := mcsfed.DNSName("web-0", "cluster-b", k); got != wantBFQDN {
		t.Fatalf("DNSName() = %q, want %q", got, wantBFQDN)
	}

	// Integer weight conservation: 5 + 5 + 2 (cluster-a) + 3 (cluster-b) = 15;
	// the not-ready weight 99 is excluded.
	if res.Topology.TotalEndpoints != 4 || res.Topology.TotalWeight != 15 {
		t.Fatalf("topology totals wrong: endpoints=%d weight=%d",
			res.Topology.TotalEndpoints, res.Topology.TotalWeight)
	}
	if err := res.Topology.CheckConservation(); err != nil {
		t.Fatalf("weight conservation violated: %v", err)
	}
	if ca := topologyCluster(t, res.Topology, "cluster-a"); ca.Weight != 12 || ca.EndpointCount != 3 {
		t.Fatalf("cluster-a topology weight/count wrong: %+v", ca)
	}
	if cb := topologyCluster(t, res.Topology, "cluster-b"); cb.Weight != 3 || cb.EndpointCount != 1 {
		t.Fatalf("cluster-b topology weight/count wrong: %+v", cb)
	}
	for _, cluster := range res.Topology.Clusters {
		for _, ep := range cluster.Endpoints {
			if ep.DNSName == "" {
				t.Fatalf("headless topology endpoint missing DNS name: %+v", ep)
			}
		}
	}
}

// TestAggregateValidationAndEmpty covers input guards used by the tuner.
func TestAggregateValidationAndEmpty(t *testing.T) {
	if _, err := mcsfed.Aggregate(key("", "x"), []mcsfed.ServiceExport{clusterExport("a", testNow)}); err == nil {
		t.Fatal("empty namespace must error")
	}
	if _, err := mcsfed.Aggregate(key("ns", ""), []mcsfed.ServiceExport{clusterExport("a", testNow)}); err == nil {
		t.Fatal("empty name must error")
	}
	if _, err := mcsfed.Aggregate(key("ns", "svc"), nil); err == nil {
		t.Fatal("no exports must error")
	}
	badCluster := clusterExport("", testNow)
	badCluster.Namespace, badCluster.Name = "ns", "svc"
	if _, err := mcsfed.Aggregate(key("ns", "svc"), []mcsfed.ServiceExport{badCluster}); err == nil {
		t.Fatal("empty clusterID must error")
	}
	dup := clusterExport("a", testNow)
	dup.Namespace, dup.Name = "ns", "svc"
	if _, err := mcsfed.Aggregate(key("ns", "svc"),
		[]mcsfed.ServiceExport{dup, dup}); err == nil {
		t.Fatal("duplicate clusterID must error")
	}
}

// TestFederationConcurrentAccess exercises the registry mutex under parallel
// apply/read/remove and is intended to run with -race.
func TestFederationConcurrentAccess(t *testing.T) {
	fed := mcsfed.NewFederation(mcsfed.WithClock(func() time.Time { return testNow }))
	k := key("concurrent", "svc")

	var wg sync.WaitGroup
	for i := 0; i < 25; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			clusterID := fmt.Sprintf("cluster-%02d", i%5)
			export := clusterExport(clusterID, at(9, i%10))
			export.Namespace = k.Namespace
			export.Name = k.Name
			export.LastHeartbeat = testNow
			if _, err := fed.Apply(export); err != nil {
				t.Errorf("concurrent Apply(%s): %v", clusterID, err)
				return
			}
			_ = fed.Result(k)
			_ = fed.Keys()
			_ = fed.Exports(k)
		}(i)
	}
	wg.Wait()

	res := fed.Result(k)
	if res == nil {
		t.Fatal("missing result after concurrent applies")
	}
	if len(res.MemberClusters) != 5 {
		t.Fatalf("member clusters = %v, want 5", res.MemberClusters)
	}
	if err := res.Topology.CheckConservation(); err != nil {
		t.Fatalf("conservation after concurrent applies: %v", err)
	}

	for i := 0; i < 5; i++ {
		clusterID := fmt.Sprintf("cluster-%02d", i)
		result, removed, err := fed.Remove(k, clusterID)
		if err != nil || !removed {
			t.Fatalf("concurrent-phase Remove(%s): removed=%v err=%v", clusterID, removed, err)
		}
		if i < 4 && (result == nil || result.WinnerCluster == "") {
			t.Fatalf("after removing %s expected a recomputed result", clusterID)
		}
	}
	if fed.Result(k) != nil || len(fed.Keys()) != 0 {
		t.Fatal("registry should be empty after removing all clusters")
	}
}
