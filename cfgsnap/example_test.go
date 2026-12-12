package cfgsnap_test

import (
	"context"
	"fmt"
	"log"
	"os"
	"path/filepath"

	"prescreen.local/ps-edc28b6440/cfgsnap"
)

func ExampleOpen() {
	dir := filepath.Join(writableTempDir(), "cfgsnap-data")

	// Default Open fsyncs every commit. Pass cfgsnap.WithoutSync() for the
	// fastest process-crash-safe mode, or cfgsnap.WithGroupCommit(0) to keep
	// per-commit fsync durability while sharing flushes across goroutines.
	store, err := cfgsnap.Open(dir)
	if err != nil {
		log.Fatal(err)
	}
	defer store.Close()

	ctx := context.Background()

	// A multi-namespace batch is strictly all-or-nothing.
	rev1, err := store.Commit(ctx, []cfgsnap.Entry{
		{Namespace: "payments", Key: "endpoint", Value: []byte("https://v1.example")},
		{Namespace: "payments", Key: "timeout", Value: []byte("3000")},
		{Namespace: "auth", Key: "issuer", Value: []byte("https://issuer.example")},
	})
	if err != nil {
		log.Fatal(err)
	}

	rev2, err := store.Commit(ctx, []cfgsnap.Entry{
		{Namespace: "payments", Key: "endpoint", Value: []byte("https://v2.example")},
	})
	if err != nil {
		log.Fatal(err)
	}

	// Read the current value or any immutable historical snapshot.
	current, _, _ := store.Get("payments", "endpoint", 0)
	old, _, _ := store.Get("payments", "endpoint", rev1)
	fmt.Printf("current=%s historical@%d=%s head=%d\n", current, rev1, old, rev2)

	snapshot, _ := store.SnapshotAt("payments", rev1)
	fmt.Printf("snapshot@%d has %d keys\n", rev1, len(snapshot))

	// Roll the whole store back to rev1 as one atomic new revision.
	restoredRev, err := store.Rollback(ctx, rev1)
	if err != nil {
		log.Fatal(err)
	}
	restored, _, _ := store.Get("payments", "endpoint", 0)
	fmt.Printf("after rollback rev=%d endpoint=%s\n", restoredRev, restored)

	// Output:
	// current=https://v2.example historical@1=https://v1.example head=2
	// snapshot@1 has 2 keys
	// after rollback rev=3 endpoint=https://v1.example
}

func writableTempDir() string {
	dir, err := os.MkdirTemp("", "cfgsnap-example-")
	if err != nil {
		log.Fatal(err)
	}
	return dir
}
