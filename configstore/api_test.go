package configstore

import "testing"

func TestPublicVersionSubtreeAndPinAliases(t *testing.T) {
	store := newTestStore(t, WithAutoReclaim(false))
	commitMust(t, store, Set("/a/x", []byte("one")))
	commitMust(t, store, Set("/a/x", []byte("two")))

	node, err := store.SubtreeVersion(1, "/a/x")
	if err != nil {
		t.Fatalf("SubtreeVersion: %v", err)
	}
	value, ok := node.Value()
	if !ok || string(value) != "one" {
		t.Fatalf("version 1 subtree value = %q ok=%v", value, ok)
	}

	if err := store.PinVersion(2); err != nil {
		t.Fatalf("PinVersion: %v", err)
	}
	var pinned bool
	for _, info := range store.History() {
		if info.Version == 2 {
			pinned = info.Pinned
		}
	}
	if !pinned {
		t.Fatal("History did not report version 2 as pinned")
	}
	store.UnpinVersion(2)
	for _, info := range store.History() {
		if info.Version == 2 && info.Pinned {
			t.Fatal("UnpinVersion did not clear pin")
		}
	}

	restored, err := store.RestoreVersion(1)
	if err != nil {
		t.Fatalf("RestoreVersion alias: %v", err)
	}
	if restored != 3 {
		t.Fatalf("RestoreVersion returned %d, want 3", restored)
	}
	requireValue(t, store.Current(), "/a/x", "one")
}
