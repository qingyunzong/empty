package zktree

import (
	"sync"
	"testing"
	"time"
)

func drain(w *ChanWatcher) []Event {
	var events []Event
	for {
		select {
		case e := <-w.Chan():
			events = append(events, e)
		default:
			return events
		}
	}
}

func waitEvents(t *testing.T, w *ChanWatcher, want int) []Event {
	t.Helper()
	events := make([]Event, 0, want)
	deadline := time.Now().Add(5 * time.Second)
	for len(events) < want && time.Now().Before(deadline) {
		select {
		case e := <-w.Chan():
			events = append(events, e)
		default:
			time.Sleep(time.Millisecond)
		}
	}
	return events
}

func TestOneTimeWatcherFiresExactlyOnce(t *testing.T) {
	tree := NewDataTree()
	w := NewChanWatcher(8)
	if _, err := tree.disp.AddOneTime("/a", w); err != nil {
		t.Fatalf("AddOneTime: %v", err)
	}
	createNode(t, tree, "/a", Persistent, 0)

	events := waitEvents(t, w, 1)
	if len(events) != 1 || events[0].Type != NodeCreated || events[0].Path != "/a" {
		t.Fatalf("events = %+v, want single NodeCreated /a", events)
	}

	// Subsequent changes must not redeliver to the consumed one-time watch.
	if _, _, err := tree.SetData("/a", []byte("x"), 1); err != nil {
		t.Fatalf("SetData: %v", err)
	}
	if _, err := tree.Delete("/a", 1); err != nil {
		t.Fatalf("Delete: %v", err)
	}
	if got := drain(w); len(got) != 0 {
		t.Fatalf("consumed one-time watch refired: %+v", got)
	}
	if tree.disp.WatchCount() != 0 {
		t.Fatalf("WatchCount = %d, want 0 after firing", tree.disp.WatchCount())
	}
}

func TestDeleteEventOrderingNodeDeletedThenChildrenChanged(t *testing.T) {
	tree := NewDataTree()
	createNode(t, tree, "/p", Container, 0)
	createNode(t, tree, "/p/c", Ephemeral, 1)

	childWatch := NewChanWatcher(4)
	parentWatch := NewChanWatcher(4)
	if _, err := tree.disp.AddOneTime("/p/c", childWatch); err != nil {
		t.Fatal(err)
	}
	if _, err := tree.disp.AddOneTime("/p", parentWatch); err != nil {
		t.Fatal(err)
	}

	commit, err := tree.Delete("/p/c", 1)
	if err != nil {
		t.Fatalf("Delete: %v", err)
	}
	if len(commit.Events) < 2 {
		t.Fatalf("commit events = %+v", commit.Events)
	}
	if commit.Events[0].Type != NodeDeleted || commit.Events[0].Path != "/p/c" {
		t.Fatalf("first event = %+v, want NodeDeleted /p/c", commit.Events[0])
	}
	if commit.Events[1].Type != NodeChildrenChanged || commit.Events[1].Path != "/p" {
		t.Fatalf("second event = %+v, want NodeChildrenChanged /p", commit.Events[1])
	}

	childEvents := waitEvents(t, childWatch, 1)
	parentEvents := waitEvents(t, parentWatch, 1)
	if childEvents[0].Type != NodeDeleted || parentEvents[0].Type != NodeChildrenChanged {
		t.Fatalf("child=%+v parent=%+v", childEvents, parentEvents)
	}
}

func TestPersistentRecursiveWatcherCoversSubtree(t *testing.T) {
	tree := NewDataTree()
	rootWatch := NewChanWatcher(16)
	if _, err := tree.disp.AddRecursive("/", rootWatch); err != nil {
		t.Fatal(err)
	}

	createNode(t, tree, "/a", Persistent, 0)
	createNode(t, tree, "/a/b", Persistent, 0)
	if _, _, err := tree.SetData("/a/b", []byte("d"), 1); err != nil {
		t.Fatal(err)
	}
	if _, err := tree.Delete("/a/b", 1); err != nil {
		t.Fatal(err)
	}

	events := waitEvents(t, rootWatch, 7)
	want := []EventType{
		NodeCreated, NodeChildrenChanged, // /a
		NodeCreated, NodeChildrenChanged, // /a/b
		NodeDataChanged,
		NodeDeleted, NodeChildrenChanged, // delete /a/b
	}
	if len(events) != len(want) {
		t.Fatalf("got %d events %+v, want %d", len(events), events, len(want))
	}
	for i, typ := range want {
		if events[i].Type != typ {
			t.Fatalf("event %d = %s, want %s (all: %+v)", i, events[i].Type, typ, events)
		}
	}

	// Persistent watcher is still registered after firing.
	if tree.disp.WatchCount() != 1 {
		t.Fatalf("WatchCount = %d, want persistent watcher retained", tree.disp.WatchCount())
	}
}

func TestRecursiveWatcherScopeAndCancellation(t *testing.T) {
	tree := NewDataTree()
	createNode(t, tree, "/a", Persistent, 0)
	createNode(t, tree, "/x", Persistent, 0)

	subWatch := NewChanWatcher(8)
	id, err := tree.disp.AddRecursive("/a", subWatch)
	if err != nil {
		t.Fatal(err)
	}
	createNode(t, tree, "/a/child", Persistent, 0)
	createNode(t, tree, "/x/child", Persistent, 0)

	events := waitEvents(t, subWatch, 2)
	for _, e := range events {
		if e.Path != "/a/child" && e.Path != "/a" {
			t.Fatalf("recursive watch leaked outside subtree: %+v", e)
		}
	}
	if !tree.disp.Remove(id) || tree.disp.Remove(id) {
		t.Fatal("watch removal must report true once then false")
	}
	createNode(t, tree, "/a/other", Persistent, 0)
	if got := drain(subWatch); len(got) != 0 {
		t.Fatalf("cancelled watcher received events: %+v", got)
	}
}

func TestMixedWatchersDeterministicOrder(t *testing.T) {
	tree := NewDataTree()
	createNode(t, tree, "/p", Container, 0)
	createNode(t, tree, "/p/e", Ephemeral, 1)

	// Registration order: one-time at child, recursive at root, one-time at parent.
	oneChild := NewChanWatcher(4)
	recRoot := NewChanWatcher(16)
	oneParent := NewChanWatcher(4)
	id1, _ := tree.disp.AddOneTime("/p/e", oneChild)
	id2, _ := tree.disp.AddRecursive("/", recRoot)
	id3, _ := tree.disp.AddOneTime("/p", oneParent)
	if id1 < 1 || id2 <= id1 || id3 <= id2 {
		t.Fatalf("registration ids not monotonic: %d %d %d", id1, id2, id3)
	}

	commit := tree.KillSessions([]int64{1})
	deleted := commit.Events[0]
	if deleted.Type != NodeDeleted || deleted.Path != "/p/e" {
		t.Fatalf("first event = %+v", deleted)
	}
	watchers := deleted.Watchers()
	if len(watchers) != 2 {
		t.Fatalf("NodeDeleted watchers = %d, want 2 (one-time + recursive)", len(watchers))
	}
	if watchers[0] != oneChild || watchers[1] != recRoot {
		t.Fatal("event watchers must follow registration-id order")
	}

	childrenChanged := commit.Events[1]
	if childrenChanged.Type != NodeChildrenChanged || childrenChanged.Path != "/p" {
		t.Fatalf("second event = %+v", childrenChanged)
	}
	watchers = childrenChanged.Watchers()
	if len(watchers) != 2 || watchers[0] != recRoot || watchers[1] != oneParent {
		t.Fatalf("parent event watchers wrong order: %d", len(watchers))
	}

	// All one-time watches are consumed; the recursive one remains.
	if tree.disp.WatchCount() != 1 {
		t.Fatalf("WatchCount = %d, only recursive watcher should remain", tree.disp.WatchCount())
	}
}

func TestWatcherDispatchIsSerialized(t *testing.T) {
	tree := NewDataTree()
	createNode(t, tree, "/p", Persistent, 0)

	var mu sync.Mutex
	var order []int
	mk := func(id int) Watcher {
		return WatcherFunc(func(Event) {
			mu.Lock()
			order = append(order, id)
			mu.Unlock()
		})
	}
	for i := 0; i < 4; i++ {
		if _, err := tree.disp.AddOneTime("/p/c", mk(i+1)); err != nil {
			t.Fatal(err)
		}
	}
	createNode(t, tree, "/p/c", Persistent, 0)

	mu.Lock()
	defer mu.Unlock()
	if len(order) != 4 {
		t.Fatalf("delivered = %v, want 4 notifications", order)
	}
	for i, id := range order {
		if id != i+1 {
			t.Fatalf("delivery order = %v, want registration order", order)
		}
	}
}
