package zktree

import (
	"sync"
	"testing"
)

func newTestEngine(t *testing.T) *Engine {
	t.Helper()
	tracker, err := NewSessionTracker(1000, 2000, 20000)
	if err != nil {
		t.Fatalf("NewSessionTracker: %v", err)
	}
	return NewEngine(tracker, NewDataTree())
}

func TestEngineCreateRejectsUnknownSessionForEphemeral(t *testing.T) {
	engine := newTestEngine(t)
	if _, _, _, err := engine.CreateNode(CreateRequest{Path: "/e", Type: Ephemeral, Owner: 42}); err != ErrNoSession {
		t.Fatalf("ephemeral with unknown session err = %v, want ErrNoSession", err)
	}

	if _, _, err := engine.CreateSession(42, 5000, 0); err != nil {
		t.Fatalf("CreateSession: %v", err)
	}
	if _, _, _, err := engine.CreateNode(CreateRequest{Path: "/e", Type: Ephemeral, Owner: 42, Time: 1}); err != nil {
		t.Fatalf("CreateNode with live session: %v", err)
	}
	// Persistent nodes never require a session.
	if _, _, _, err := engine.CreateNode(CreateRequest{Path: "/p", Type: Persistent, Time: 1}); err != nil {
		t.Fatalf("persistent create: %v", err)
	}
}

func TestEngineExpiryCascadesEphemeralNodes(t *testing.T) {
	engine := newTestEngine(t)

	for _, id := range []int64{1, 2} {
		if _, _, err := engine.CreateSession(id, 4000, 0); err != nil {
			t.Fatalf("CreateSession(%d): %v", id, err)
		}
	}
	if _, _, err := engine.CreateSession(3, 4000, 0); err != nil {
		t.Fatal(err)
	}

	// Interleave nodes from two sessions plus a survivor.
	mustCreate := func(p string, typ NodeType, owner int64) string {
		t.Helper()
		finalPath, _, _, err := engine.CreateNode(CreateRequest{Path: p, Type: typ, Owner: owner, Time: 1})
		if err != nil {
			t.Fatalf("CreateNode(%s): %v", p, err)
		}
		return finalPath
	}
	pathA := mustCreate("/a-", EphemeralSequential, 1)
	mustCreate("/b", Ephemeral, 2)
	pathC := mustCreate("/c-", EphemeralSequential, 1)
	mustCreate("/keep", Ephemeral, 3)
	mustCreate("/persist", Persistent, 0)

	// Session 3 stays alive: a heartbeat at 4000 moves its bucket to 9000.
	if _, err := engine.TouchSession(3, 4000); err != nil {
		t.Fatalf("TouchSession(3): %v", err)
	}

	expired, commit := engine.ExpireSessions(6000)
	if len(expired) != 2 || expired[0] != 1 || expired[1] != 2 {
		t.Fatalf("expired sessions = %v, want [1 2]", expired)
	}

	for _, p := range []string{pathA, "/b", pathC} {
		if engine.Tree().Exists(p) {
			t.Fatalf("expired ephemeral node %s still exists", p)
		}
	}
	if !engine.Tree().Exists("/keep") || !engine.Tree().Exists("/persist") {
		t.Fatal("live-session and persistent nodes must survive expiry")
	}

	// Every event carries a strictly increasing commit sequence (paired
	// NodeDeleted/ChildrenChanged events share one zxid) and the commit
	// presents deletes in deterministic creation-zxid order.
	var prevSeq uint64
	var prevZxid int64
	var deleted []string
	for _, event := range commit.Events {
		if event.EventSeq <= prevSeq || event.Zxid < prevZxid {
			t.Fatalf("event ordering broken: seq=%d zxid=%d", event.EventSeq, event.Zxid)
		}
		prevSeq = event.EventSeq
		prevZxid = event.Zxid
		if event.Type == NodeDeleted {
			deleted = append(deleted, event.Path)
		}
	}
	want := []string{pathA, "/b", pathC}
	if len(deleted) != len(want) {
		t.Fatalf("deleted order = %v, want %v", deleted, want)
	}
	for i := range want {
		if deleted[i] != want[i] {
			t.Fatalf("deleted order = %v, want %v", deleted, want)
		}
	}

	// A second sweep must be a no-op.
	expired, empty := engine.ExpireSessions(6000)
	if len(expired) != 0 || len(empty.Events) != 0 {
		t.Fatalf("repeated sweep must be empty: %v %+v", expired, empty)
	}
}

func TestEngineCloseAndReconnectKeepEphemeralsSafe(t *testing.T) {
	engine := newTestEngine(t)
	if _, _, err := engine.CreateSession(9, 6000, 0); err != nil {
		t.Fatal(err)
	}
	if _, _, _, err := engine.CreateNode(CreateRequest{Path: "/e1", Type: Ephemeral, Owner: 9, Time: 1}); err != nil {
		t.Fatal(err)
	}

	// Reconnect before timeout: renewal only, ephemeral nodes untouched.
	deadline, paths, err := engine.Reconnect(9, 2000)
	if err != nil {
		t.Fatalf("Reconnect: %v", err)
	}
	if deadline <= 2000 || len(paths) != 1 || paths[0] != "/e1" {
		t.Fatalf("Reconnect deadline=%d paths=%v", deadline, paths)
	}
	if !engine.Tree().Exists("/e1") {
		t.Fatal("reconnect must not delete ephemeral nodes")
	}

	// Explicit close performs the same cascade as timeout expiry.
	commit, err := engine.CloseSession(9)
	if err != nil {
		t.Fatalf("CloseSession: %v", err)
	}
	if engine.Sessions().CheckSession(9) || engine.Tree().Exists("/e1") {
		t.Fatal("closed session and its ephemeral node must be gone")
	}
	if len(commit.Events) == 0 {
		t.Fatal("close must produce watcher events")
	}
	if _, err := engine.CloseSession(9); err != ErrNoSession {
		t.Fatalf("double close err = %v, want ErrNoSession", err)
	}
}

func TestEngineExpiryWithContainersAndWatchers(t *testing.T) {
	engine := newTestEngine(t)
	if _, _, err := engine.CreateSession(5, 4000, 0); err != nil {
		t.Fatal(err)
	}

	mustCreate := func(p string, typ NodeType, owner int64) {
		t.Helper()
		if _, _, _, err := engine.CreateNode(CreateRequest{Path: p, Type: typ, Owner: owner, Time: 1}); err != nil {
			t.Fatalf("CreateNode(%s): %v", p, err)
		}
	}
	mustCreate("/q", Container, 0)
	mustCreate("/q/inner", Container, 0)
	mustCreate("/q/inner/e", Ephemeral, 5)

	recWatcher := NewChanWatcher(32)
	if _, err := engine.WatchPersistentRecursive("/", recWatcher); err != nil {
		t.Fatal(err)
	}
	oneWatcher := NewChanWatcher(8)
	if _, err := engine.WatchOneTime("/q/inner/e", oneWatcher); err != nil {
		t.Fatal(err)
	}

	_, commit := engine.ExpireSessions(5000)

	// The whole cascade is one atomic commit: leaf -> inner -> root containers.
	var deleted []string
	for _, event := range commit.Events {
		if event.Type == NodeDeleted {
			deleted = append(deleted, event.Path)
		}
	}
	want := []string{"/q/inner/e", "/q/inner", "/q"}
	if len(deleted) != len(want) {
		t.Fatalf("deleted cascade = %v, want %v", deleted, want)
	}
	for i := range want {
		if deleted[i] != want[i] {
			t.Fatalf("deleted cascade = %v, want %v", deleted, want)
		}
	}

	// One-time watcher fires exactly once even though the cascade continues.
	oneEvents := waitEvents(t, oneWatcher, 1)
	if len(oneEvents) != 1 || oneEvents[0].Type != NodeDeleted {
		t.Fatalf("one-time events = %+v", oneEvents)
	}

	// Recursive watcher observes all six events in commit order.
	recEvents := waitEvents(t, recWatcher, len(commit.Events))
	if len(recEvents) != len(commit.Events) {
		t.Fatalf("recursive events = %d, want %d (%+v)", len(recEvents), len(commit.Events), recEvents)
	}
	for i, event := range commit.Events {
		if recEvents[i].Type != event.Type || recEvents[i].Path != event.Path || recEvents[i].Zxid != event.Zxid {
			t.Fatalf("recursive event %d mismatch: %+v vs %+v", i, recEvents[i], event)
		}
	}
}

func TestEngineConcurrentHeartbeatsAndExpiry(t *testing.T) {
	engine := newTestEngine(t)
	const sessions = 20_000
	for id := int64(1); id <= sessions; id++ {
		if _, _, err := engine.CreateSession(id, 10000, 0); err != nil {
			t.Fatalf("CreateSession(%d): %v", id, err)
		}
		if _, _, _, err := engine.CreateNode(CreateRequest{
			Path:  "/e-",
			Type:  EphemeralSequential,
			Owner: id,
			Time:  1,
		}); err != nil {
			t.Fatalf("ephemeral create for %d: %v", id, err)
		}
	}

	stop := make(chan struct{})
	var wg sync.WaitGroup
	for worker := 0; worker < 8; worker++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			for {
				select {
				case <-stop:
					return
				default:
				}
				for i := 0; i < 500; i++ {
					id := int64((worker*500+i)%sessions) + 1
					if _, err := engine.TouchSession(id, 3000); err != nil {
						return
					}
				}
			}
		}(worker)
	}

	// Sessions were created at now=0 with timeout 10000, landing in bucket
	// 11000. Heartbeats at 3000 push them to bucket 14000; sweeps before that
	// deadline must remove nothing.
	for i := 0; i < 5; i++ {
		expired, _ := engine.ExpireSessions(10999)
		if len(expired) != 0 {
			t.Fatalf("early sweep expired %d sessions", len(expired))
		}
	}
	close(stop)
	wg.Wait()

	if engine.Sessions().SessionCount() != sessions {
		t.Fatalf("live sessions = %d, want %d", engine.Sessions().SessionCount(), sessions)
	}

	// Final sweep after all deadlines expires everything and cleans the tree.
	expired, commit := engine.ExpireSessions(1_000_000)
	if len(expired) != sessions {
		t.Fatalf("final sweep expired %d, want %d", len(expired), sessions)
	}
	if engine.Sessions().SessionCount() != 0 {
		t.Fatal("all sessions must be gone")
	}
	children, err := engine.Tree().Children("/")
	if err != nil {
		t.Fatal(err)
	}
	if len(children) != 0 {
		t.Fatalf("root children after cascade = %v, want empty", children)
	}
	var prevSeq uint64
	for _, event := range commit.Events {
		if event.EventSeq <= prevSeq {
			t.Fatal("cascade event sequence must be strictly increasing")
		}
		prevSeq = event.EventSeq
	}
}
