package zktree

import (
	"errors"
	"strings"
	"testing"
)

func newTestTree(t *testing.T) *DataTree {
	t.Helper()
	return NewDataTree()
}

func createNode(t *testing.T, tree *DataTree, p string, typ NodeType, owner int64) string {
	t.Helper()
	finalPath, _, _, err := tree.Create(CreateRequest{Path: p, Type: typ, Owner: owner, Time: 10})
	if err != nil {
		t.Fatalf("Create(%s): %v", p, err)
	}
	return finalPath
}

func TestCreateAllNodeTypes(t *testing.T) {
	tree := newTestTree(t)
	createNode(t, tree, "/persist", Persistent, 0)
	createNode(t, tree, "/eph", Ephemeral, 1)
	createNode(t, tree, "/ps-", PersistentSequential, 0)
	epSeq := createNode(t, tree, "/es-", EphemeralSequential, 2)

	if epSeq != "/es-0000000004" {
		t.Fatalf("ephemeral sequential path = %q, want /es-0000000004 (root cversion)", epSeq)
	}
	if _, _, _, err := tree.Create(CreateRequest{Path: "/x", Type: Ephemeral, Owner: 0}); err == nil {
		t.Fatal("ephemeral create without owner must fail")
	}
	if _, _, _, err := tree.Create(CreateRequest{Path: "/nope/x", Type: Persistent}); !errors.Is(err, ErrNoNode) {
		t.Fatalf("create under missing parent err = %v, want ErrNoNode", err)
	}
	if _, _, _, err := tree.Create(CreateRequest{Path: "/persist", Type: Persistent}); !errors.Is(err, ErrNodeExists) {
		t.Fatalf("duplicate create err = %v, want ErrNodeExists", err)
	}
	for _, bad := range []string{"relative", "/a//b", "/a/../b", "/a/./b"} {
		if _, _, _, err := tree.Create(CreateRequest{Path: bad, Type: Persistent}); err == nil {
			t.Fatalf("Create(%q) should fail path validation", bad)
		}
	}
}

func TestEphemeralCannotHaveChildren(t *testing.T) {
	tree := newTestTree(t)
	createNode(t, tree, "/eph", Ephemeral, 1)

	_, _, _, err := tree.Create(CreateRequest{Path: "/eph/child", Type: Persistent})
	if !errors.Is(err, ErrEphemeralOnEphemeral) {
		t.Fatalf("child under ephemeral err = %v, want ErrEphemeralOnEphemeral", err)
	}
	_, _, _, err = tree.Create(CreateRequest{Path: "/eph/child", Type: Ephemeral, Owner: 2})
	if !errors.Is(err, ErrEphemeralOnEphemeral) {
		t.Fatalf("ephemeral child under ephemeral err = %v, want ErrEphemeralOnEphemeral", err)
	}

	// A persistent sibling still accepts children.
	createNode(t, tree, "/persist", Persistent, 0)
	createNode(t, tree, "/persist/child", Ephemeral, 2)
}

func TestSequentialCountersArePerParentAndMonotonic(t *testing.T) {
	tree := newTestTree(t)
	createNode(t, tree, "/a", Container, 0)
	createNode(t, tree, "/b", Container, 0)

	var got []string
	for i := 0; i < 3; i++ {
		p, _, _, err := tree.Create(CreateRequest{Path: "/a/seq-", Type: PersistentSequential})
		if err != nil {
			t.Fatalf("create seq %d: %v", i, err)
		}
		got = append(got, p)
	}
	want := []string{"/a/seq-0000000001", "/a/seq-0000000002", "/a/seq-0000000003"}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("seq path %d = %q, want %q", i, got[i], want[i])
		}
	}

	// Counter is parent-local and independent.
	p := createNode(t, tree, "/b/seq-", PersistentSequential, 0)
	if p != "/b/seq-0000000001" {
		t.Fatalf("sibling parent counter = %q, want ...0000000001", p)
	}

	// Non-sequential child changes still advance cversion (ZK semantics),
	// and the next sequential suffix follows cversion, never going backwards.
	createNode(t, tree, "/a/plain", Persistent, 0)
	p = createNode(t, tree, "/a/seq-", PersistentSequential, 0)
	if p != "/a/seq-0000000005" {
		t.Fatalf("counter after plain child = %q, want ...0000000005", p)
	}
}

func TestSequentialCounterInt32Overflow(t *testing.T) {
	tree := newTestTree(t)
	createNode(t, tree, "/c", Container, 0)
	node := tree.lockedNode("/c")
	node.Stat.Cversion = int32(seqLimit - 1)

	_, _, _, err := tree.Create(CreateRequest{Path: "/c/seq-", Type: PersistentSequential})
	if !errors.Is(err, ErrSequenceOverflow) {
		t.Fatalf("overflow err = %v, want ErrSequenceOverflow", err)
	}
	// The exhausted parent must remain usable for normal children.
	createNode(t, tree, "/c/plain", Persistent, 0)
}

func TestDeleteRules(t *testing.T) {
	tree := newTestTree(t)
	createNode(t, tree, "/p", Persistent, 0)
	createNode(t, tree, "/p/child", Persistent, 0)

	if _, err := tree.Delete("/p", 1); err == nil || !strings.Contains(err.Error(), "children") {
		t.Fatalf("delete non-leaf err = %v, want children error", err)
	}
	if _, err := tree.Delete("/", 1); !errors.Is(err, ErrRootInvalid) {
		t.Fatalf("delete root err = %v, want ErrRootInvalid", err)
	}
	if _, err := tree.Delete("/missing", 1); !errors.Is(err, ErrNoNode) {
		t.Fatalf("delete missing err = %v, want ErrNoNode", err)
	}
	if _, err := tree.Delete("/p/child", 1); err != nil {
		t.Fatalf("delete leaf: %v", err)
	}
	if tree.Exists("/p/child") {
		t.Fatal("deleted child still present")
	}
}

func TestContainerRecycledAfterLastChildDeleted(t *testing.T) {
	tree := newTestTree(t)
	createNode(t, tree, "/q", Container, 0)
	createNode(t, tree, "/q/a", Persistent, 0)
	createNode(t, tree, "/q/b", Persistent, 0)

	if _, err := tree.Delete("/q/a", 1); err != nil {
		t.Fatalf("delete /q/a: %v", err)
	}
	if !tree.Exists("/q") || tree.PendingContainers() != 0 {
		t.Fatal("container with remaining children must stay")
	}

	commit, err := tree.Delete("/q/b", 1)
	if err != nil {
		t.Fatalf("delete /q/b: %v", err)
	}
	if tree.Exists("/q") {
		t.Fatal("empty container must be recycled")
	}
	if tree.PendingContainers() != 0 {
		t.Fatal("container queue must be drained inside the commit")
	}
	// The final delete produces NodeDeleted + NodeChildrenChanged for /q/b,
	// then recycling /q itself appends another NodeDeleted/ChildrenChanged pair.
	if len(commit.Events) != 4 {
		t.Fatalf("commit events = %d, want 4", len(commit.Events))
	}
	last := commit.Events[2]
	if last.Type != NodeDeleted || last.Path != "/q" {
		t.Fatalf("recycle event = %+v, want NodeDeleted /q", last)
	}
}

func TestContainerCascadeRecycling(t *testing.T) {
	tree := newTestTree(t)
	createNode(t, tree, "/outer", Container, 0)
	createNode(t, tree, "/outer/inner", Container, 0)
	createNode(t, tree, "/outer/inner/leaf", Ephemeral, 7)

	commit := tree.KillSessions([]int64{7})
	if tree.Exists("/outer/inner/leaf") || tree.Exists("/outer/inner") || tree.Exists("/outer") {
		t.Fatal("ephemeral expiry must cascade through empty containers")
	}
	paths := make([]string, 0, len(commit.Events))
	for _, event := range commit.Events {
		paths = append(paths, event.Path)
	}
	wantPaths := []string{
		"/outer/inner/leaf", "/outer/inner",
		"/outer/inner", "/outer",
		"/outer", "/",
	}
	if len(paths) != len(wantPaths) {
		t.Fatalf("event paths = %v, want %v", paths, wantPaths)
	}
	for i := range wantPaths {
		if paths[i] != wantPaths[i] {
			t.Fatalf("event path %d = %q, want %q (all: %v)", i, paths[i], wantPaths[i], paths)
		}
	}
}

func TestContainerRefilledWhileQueuedSurvives(t *testing.T) {
	tree := newTestTree(t)
	createNode(t, tree, "/q", Container, 0)
	createNode(t, tree, "/q/eph", Ephemeral, 7)

	// Session expiry enqueues /q and drains it in the same commit, so the
	// container is recycled normally.
	tree.KillSessions([]int64{7})
	if tree.Exists("/q") {
		t.Fatal("emptied container must be recycled by the kill commit")
	}

	// Recreate the container and verify a maintenance sweep skips a container
	// that still has children, while reclaiming one that stays empty.
	createNode(t, tree, "/busy", Container, 0)
	createNode(t, tree, "/busy/child", Persistent, 0)
	if err := tree.EnqueueContainerIfEmpty("/busy"); err != nil {
		t.Fatalf("EnqueueContainerIfEmpty busy: %v", err)
	}
	if !tree.Exists("/busy") || !tree.Exists("/busy/child") {
		t.Fatal("non-empty container must survive a maintenance sweep")
	}

	createNode(t, tree, "/empty", Container, 0)
	if err := tree.EnqueueContainerIfEmpty("/empty"); err != nil {
		t.Fatalf("EnqueueContainerIfEmpty empty: %v", err)
	}
	if tree.Exists("/empty") {
		t.Fatal("empty container must be reclaimed by maintenance sweep")
	}
	if tree.PendingContainers() != 0 {
		t.Fatal("queue must be empty after sweep")
	}

	if err := tree.EnqueueContainerIfEmpty("/missing"); err != ErrNoNode {
		t.Fatalf("missing container err = %v, want ErrNoNode", err)
	}
}

func TestKillSessionsOrderingAndIsolation(t *testing.T) {
	tree := newTestTree(t)
	createNode(t, tree, "/s1", Ephemeral, 1)
	createNode(t, tree, "/s2", Ephemeral, 2)
	s1bPath := createNode(t, tree, "/s1b", EphemeralSequential, 1)
	createNode(t, tree, "/keep", Ephemeral, 3)

	commit := tree.KillSessions([]int64{2, 1})
	if tree.Exists("/s1") || tree.Exists("/s2") || tree.Exists(s1bPath) {
		t.Fatal("all ephemeral nodes of expired sessions must be gone")
	}
	if !tree.Exists("/keep") {
		t.Fatal("ephemeral nodes of live sessions must survive")
	}

	// Victims are ordered by creation zxid regardless of input session order.
	var deletedPaths []string
	var prevZxid int64
	for _, event := range commit.Events {
		if event.Type != NodeDeleted {
			continue
		}
		deletedPaths = append(deletedPaths, event.Path)
		if event.Zxid <= prevZxid {
			t.Fatalf("delete zxid not strictly increasing at %s", event.Path)
		}
		prevZxid = event.Zxid
	}
	want := []string{"/s1", "/s2", s1bPath}
	if len(deletedPaths) != len(want) {
		t.Fatalf("deleted order = %v, want %v", deletedPaths, want)
	}
	for i := range want {
		if deletedPaths[i] != want[i] {
			t.Fatalf("deleted order = %v, want %v", deletedPaths, want)
		}
	}
}

func TestSetDataBumpsVersion(t *testing.T) {
	tree := newTestTree(t)
	createNode(t, tree, "/d", Persistent, 0)
	stat, _, err := tree.SetData("/d", []byte("v1"), 1)
	if err != nil {
		t.Fatalf("SetData: %v", err)
	}
	if stat.Version != 1 || stat.DataLength != 2 {
		t.Fatalf("stat after first set = %+v", stat)
	}
	stat, _, _ = tree.SetData("/d", []byte("v22"), 2)
	if stat.Version != 2 || stat.Mzxid <= stat.Czxid {
		t.Fatalf("stat after second set = %+v", stat)
	}
	if _, _, err := tree.SetData("/missing", nil, 1); !errors.Is(err, ErrNoNode) {
		t.Fatalf("SetData missing err = %v, want ErrNoNode", err)
	}
}
