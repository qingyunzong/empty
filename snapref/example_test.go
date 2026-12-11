package snapref_test

import (
	"fmt"
	"os"
	"path/filepath"

	"prescreen.local/ps-fac1f5c682/snapref"
)

// reclaimer records the durable watermark it was asked to reclaim below.
type reclaimer struct{ lastWatermark uint64 }

func (r *reclaimer) ReclaimBelow(watermark uint64) error {
	r.lastWatermark = watermark
	return nil
}

func ExampleManager() {
	dir := filepath.Join(os.TempDir(), fmt.Sprintf("snapref-example-%d", os.Getpid()))
	_ = os.RemoveAll(dir)
	defer os.RemoveAll(dir)
	mgr, err := snapref.Open(snapref.Options{Directory: dir})
	if err != nil {
		fmt.Println("open error:", err)
		return
	}

	// Advance the global commit version a few times.
	for i := 0; i < 5; i++ {
		if _, err := mgr.Bump(); err != nil {
			fmt.Println("bump error:", err)
			return
		}
	}

	// Pin a read-only view at the current version (5).
	view, err := mgr.Register()
	if err != nil {
		fmt.Println("register error:", err)
		return
	}
	fmt.Println("pinned version:", view.Version())

	// Keep advancing; the old view remains valid.
	if _, err := mgr.Bump(); err != nil {
		fmt.Println("bump error:", err)
		return
	}
	fmt.Println("current version:", mgr.CurrentVersion())

	// Reclaim cannot pass the oldest pinned view, so the watermark stays at 5.
	r := &reclaimer{}
	wm, err := mgr.Reclaim(r)
	if err != nil {
		fmt.Println("reclaim error:", err)
		return
	}
	fmt.Println("watermark while view alive:", wm)

	// Releasing the view lets the watermark advance to the global version.
	if err := view.Release(); err != nil {
		fmt.Println("release error:", err)
		return
	}
	wm, err = mgr.Reclaim(r)
	if err != nil {
		fmt.Println("reclaim error:", err)
		return
	}
	fmt.Println("watermark after release:", wm)

	if err := mgr.Close(); err != nil {
		fmt.Println("close error:", err)
		return
	}
	// Output:
	// pinned version: 5
	// current version: 6
	// watermark while view alive: 5
	// watermark after release: 6
}
