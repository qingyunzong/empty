package mvccwatermark_test

import (
	"fmt"

	mvccwatermark "prescreen.local/ps-d225d7bd90/mvccwatermark"
)

func ExampleRegistry() {
	registry := mvccwatermark.NewRegistry()
	longView := registry.Begin()
	shortView := registry.Begin()

	fmt.Println(registry.Watermark() == longView.Seq())

	shortView.Release()
	fmt.Println(registry.Watermark() == longView.Seq())

	longView.Release()
	fmt.Println(registry.Watermark() == mvccwatermark.NoWatermark)

	// Output:
	// true
	// true
	// true
}

func ExampleEvaluateTombstone() {
	decision := mvccwatermark.EvaluateTombstone(mvccwatermark.TombstoneInput{
		TombstoneSeq:      20,
		Layer:             0,
		OlderValueRemains: true,
		Watermark:         mvccwatermark.NoWatermark,
	})
	fmt.Println(decision.Verdict)
	// Output: retain
}
