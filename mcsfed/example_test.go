package mcsfed_test

import (
	"fmt"
	"time"

	"prescreen.local/ps-dc2bd3ebab/mcsfed"
)

// ExampleAggregate shows the tuner-facing entry point: merge the
// ServiceExport declarations of all member clusters for one (namespace, name)
// and read the deterministic winner, adjudicated spec and Conflict conditions.
func ExampleAggregate() {
	created := time.Date(2026, 12, 8, 9, 0, 0, 0, time.UTC)
	k := mcsfed.Key{Namespace: "prod", Name: "api"}
	exports := []mcsfed.ServiceExport{
		{
			Namespace:         "prod",
			Name:              "api",
			ClusterID:         "cluster-b",
			CreationTimestamp: created,
			Type:              mcsfed.ServiceTypeHeadless,
			Ports:             []mcsfed.Port{{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP, AppProtocol: "http"}},
		},
		{
			Namespace:         "prod",
			Name:              "api",
			ClusterID:         "cluster-a",
			CreationTimestamp: created,
			Type:              mcsfed.ServiceTypeClusterSetIP,
			SessionAffinity:   mcsfed.SessionAffinityClientIP,
			Ports:             []mcsfed.Port{{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP, AppProtocol: "http"}},
		},
	}

	result, err := mcsfed.Aggregate(k, exports, mcsfed.WithObservedAt(created))
	if err != nil {
		fmt.Println("aggregate error:", err)
		return
	}

	fmt.Println("winner:", result.WinnerCluster)
	fmt.Println("type:", result.Spec.Type)
	fmt.Println("affinity:", result.Spec.SessionAffinity)
	for _, cond := range result.ConflictList {
		fmt.Printf("conflict: cluster=%s reason=%s expected=%s actual=%s\n",
			cond.ClusterID, cond.Reason, cond.Expected, cond.Actual)
	}

	// Output:
	// winner: cluster-a
	// type: ClusterSetIP
	// affinity: ClientIP
	// conflict: cluster=cluster-b reason=ServiceTypeMismatch expected=ClusterSetIP actual=Headless
	// conflict: cluster=cluster-b reason=SessionAffinityMismatch expected=ClientIP actual=None
}

// ExampleFederation demonstrates the stateful registry used by a reconciler
// loop: apply declarations, then withdraw the winner and observe immediate
// re-election with no residue.
func ExampleFederation() {
	clock := time.Date(2026, 12, 8, 12, 0, 0, 0, time.UTC)
	fed := mcsfed.NewFederation(
		mcsfed.WithClock(func() time.Time { return clock }),
		mcsfed.WithHeartbeatTTL(time.Minute),
	)
	k := mcsfed.Key{Namespace: "prod", Name: "api"}

	_, _ = fed.Apply(mcsfed.ServiceExport{
		Namespace: k.Namespace, Name: k.Name, ClusterID: "cluster-a",
		CreationTimestamp: clock.Add(-2 * time.Hour), LastHeartbeat: clock,
		Type:  mcsfed.ServiceTypeClusterSetIP,
		Ports: []mcsfed.Port{{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP}},
	})
	_, _ = fed.Apply(mcsfed.ServiceExport{
		Namespace: k.Namespace, Name: k.Name, ClusterID: "cluster-b",
		CreationTimestamp: clock.Add(-1 * time.Hour), LastHeartbeat: clock,
		Type:  mcsfed.ServiceTypeHeadless,
		Ports: []mcsfed.Port{{Name: "http", Port: 80, Protocol: mcsfed.ProtocolTCP}},
	})

	fmt.Println("initial winner:", fed.Result(k).WinnerCluster)

	result, removed, err := fed.Remove(k, "cluster-a")
	if err != nil || !removed {
		fmt.Println("withdraw failed:", removed, err)
		return
	}
	fmt.Println("reelected winner:", result.WinnerCluster)
	fmt.Println("reelected type:", result.Spec.Type)

	reports := fed.ExpireStale(clock.Add(2 * time.Minute))
	fmt.Println("expired keys:", len(reports))

	// Output:
	// initial winner: cluster-a
	// reelected winner: cluster-b
	// reelected type: Headless
	// expired keys: 1
}
