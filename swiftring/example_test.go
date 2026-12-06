package swiftring_test

import (
	"fmt"
	"time"

	"prescreen.local/ps-0d8d07675f/swiftring"
)

// ExampleBuilder shows the end-to-end control-plane workflow: build a
// topology-weighted ring, inspect placement/dispersion and iterate the
// deterministic handoff chain.
func ExampleBuilder() {
	clock := swiftring.NewFakeClock(time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC))
	builder, err := swiftring.NewBuilder(6, 3, time.Hour, swiftring.WithClock(clock.Clock()))
	if err != nil {
		panic(err)
	}
	for _, region := range []string{"r1", "r2", "r3"} {
		for _, zone := range []string{"z1", "z2"} {
			for _, server := range []string{"s1", "s2"} {
				builder.AddDevice(region, zone, server, "d1", 100)
			}
		}
	}

	ring, report, err := builder.Rebalance()
	if err != nil {
		panic(err)
	}

	dispersion := ring.DispersionReport()
	handoffs := ring.GetMoreNodes(0).Collect()
	chain := ring.GetHandoffChain(0)

	fmt.Printf("initial=%v partitions=%d rows=%d\n", report.Initial, ring.PartitionCount(), ring.ReplicaRows())
	fmt.Printf("primary replicas=%d conflictRate=%.2f overload=%.4f\n",
		len(ring.GetNodes(0)), dispersion.ConflictRate, ring.OverloadRate())
	fmt.Printf("handoff candidates=%d full chain=%d alive=%d\n",
		len(handoffs), len(chain), len(ring.AliveDevices()))

	// Output:
	// initial=true partitions=64 rows=3
	// primary replicas=3 conflictRate=0.00 overload=0.0000
	// handoff candidates=9 full chain=12 alive=12
}
