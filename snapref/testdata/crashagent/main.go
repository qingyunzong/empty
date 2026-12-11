// Command crashagent drives snapref + segstore through concurrent version
// advances, view registration/release and segment reclamation, then either
// exits cleanly or kills itself at a chosen moment. It is spawned by the
// crash-integration tests to prove conservation across real SIGKILL.
//
// Usage:
//
//	crashagent -dir <root> -cycles <n> -crash <none|mid|reclaim|flush>
//
// On every clean or crashed run, segment versions belonging to views that
// survive are guaranteed present on disk by the snapref watermark protocol.
package main

import (
	"flag"
	"fmt"
	"log"
	"os"
	"runtime"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"prescreen.local/ps-fac1f5c682/snapref"
	"prescreen.local/ps-fac1f5c682/snapref/segstore"
)

func main() {
	dir := flag.String("dir", "", "data root directory")
	cycles := flag.Int("cycles", 2000, "operations per worker phase")
	mode := flag.String("crash", "none", "none|mid|reclaim|flush")
	workers := flag.Int("workers", 4, "concurrent workers")
	flag.Parse()

	if *dir == "" {
		log.Fatal("-dir is required")
	}
	if err := os.MkdirAll(*dir, 0o755); err != nil {
		log.Fatal(err)
	}

	mgr, err := snapref.Open(snapref.Options{Directory: *dir + "/meta"})
	if err != nil {
		log.Fatalf("open snapref: %v", err)
	}
	store, err := segstore.Open(*dir)
	if err != nil {
		log.Fatalf("open segstore: %v", err)
	}

	var version atomic.Uint64
	var stop atomic.Bool
	var workerWG sync.WaitGroup
	var reclaimerWG sync.WaitGroup

	// Worker: advance version, write its segment, register a view, briefly
	// read through it, then release. Reads assert the pinned segment exists.
	for w := 0; w < *workers; w++ {
		workerWG.Add(1)
		go func() {
			defer workerWG.Done()
			for i := 0; i < *cycles && !stop.Load(); i++ {
				v, err := mgr.Bump()
				if err != nil {
					log.Printf("bump: %v", err)
					return
				}
				if err := store.Put(v, []byte(fmt.Sprintf("payload-%d", v))); err != nil {
					log.Printf("put: %v", err)
					return
				}
				version.Store(v)
				view, err := mgr.RegisterAt(v)
				if err != nil {
					log.Printf("register: %v", err)
					return
				}
				if ok, err := store.Has(view.Version()); err != nil || !ok {
					log.Printf("invariant violated: view %d segment missing ok=%v err=%v",
						view.Version(), ok, err)
					os.Exit(2)
				}
				if i%4 == 0 {
					if err := view.Release(); err != nil {
						log.Printf("release: %v", err)
						return
					}
				}
				runtime.Gosched()
			}
		}()
	}

	// Reclaimer loop: durable checkpoint first, physical delete second.
	reclaimerWG.Add(1)
	go func() {
		defer reclaimerWG.Done()
		for !stop.Load() {
			time.Sleep(2 * time.Millisecond)
			wm, err := mgr.Reclaim(store)
			if err != nil {
				log.Printf("reclaim: %v", err)
				return
			}
			if *mode == "reclaim" && wm > 0 {
				killSelf("reclaim")
			}
		}
	}()

	if *mode == "none" {
		workerWG.Wait()
		stop.Store(true)
		reclaimerWG.Wait()
		if err := mgr.Sync(); err != nil {
			log.Fatal(err)
		}
		if _, err := mgr.Reclaim(store); err != nil {
			log.Fatalf("final reclaim: %v", err)
		}
		if err := mgr.Close(); err != nil {
			log.Fatalf("close: %v", err)
		}
		fmt.Printf("DONE version=%d views=%d watermark=%d\n",
			mgr.CurrentVersion(), len(mgr.ActiveViews()), mgr.SafeWatermark())
		return
	}

	switch *mode {
	case "mid":
		time.Sleep(5 * time.Millisecond)
		killSelf("mid")
	case "flush":
		// Crash while unsynchronized buffered frames may exist.
		time.Sleep(3 * time.Millisecond)
		_ = mgr.Sync()
		killSelf("flush")
	case "reclaim":
		// The reclaimer goroutine kills the process at the first durably
		// checkpointed watermark (possibly mid physical deletion).
		time.Sleep(3 * time.Second)
		log.Fatal("reclaim crash trigger never fired")
	default:
		log.Fatalf("unknown crash mode %q", *mode)
	}
}

func killSelf(stage string) {
	fmt.Printf("CRASH stage=%s pid=%d\n", stage, os.Getpid())
	// SIGKILL cannot be trapped or deferred: exercises true hard-kill path.
	_ = syscall.Kill(os.Getpid(), syscall.SIGKILL)
	select {} // unreachable
}
