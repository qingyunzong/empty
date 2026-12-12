package configstore

import (
	"errors"
	"fmt"
	"strings"
)

var (
	// ErrInvalidPath is returned when a path contains empty, dot, or dot-dot segments.
	ErrInvalidPath = errors.New("configstore: invalid path")
	// ErrPathNotFound is returned when a subtree or path does not exist.
	ErrPathNotFound = errors.New("configstore: path not found")
	// ErrVersionNotFound is returned when a requested historical version was reclaimed.
	ErrVersionNotFound = errors.New("configstore: version not found")
	// ErrClosed is returned after the store has been closed.
	ErrClosed = errors.New("configstore: store closed")
	// ErrStoreBroken is returned after an unrecoverable WAL I/O failure.
	ErrStoreBroken = errors.New("configstore: store is broken")
)

const maxPathBytes = 1 << 20

// ParsePath converts a slash-separated configuration path into immutable segments.
// An empty path and "/" both address the root tree.
func ParsePath(path string) ([]string, error) {
	if len(path) > maxPathBytes {
		return nil, fmt.Errorf("%w: path too long", ErrInvalidPath)
	}
	if path == "" || path == "/" {
		return []string{}, nil
	}

	normalized := strings.TrimPrefix(path, "/")
	normalized = strings.TrimSuffix(normalized, "/")
	parts := strings.Split(normalized, "/")
	for _, part := range parts {
		if part == "" || part == "." || part == ".." {
			return nil, fmt.Errorf("%w: %q", ErrInvalidPath, path)
		}
	}
	return parts, nil
}

// PathString renders path segments as a canonical absolute path.
func PathString(parts []string) string {
	if len(parts) == 0 {
		return "/"
	}
	return "/" + strings.Join(parts, "/")
}

// ChangeType describes the mutation applied to one configuration path.
type ChangeType uint8

const (
	// ChangeSet stores a scalar value at the path while preserving its children.
	ChangeSet ChangeType = iota + 1
	// ChangeDelete removes the path node and every descendant.
	ChangeDelete
	// ChangeClearValue removes only the scalar at the path and keeps its children.
	ChangeClearValue
)

// Change is one operation in an atomic batch.
type Change struct {
	Path  string
	Type  ChangeType
	Value []byte
}

// Set creates a Set change. The value is copied by the store.
func Set(path string, value []byte) Change {
	return Change{Path: path, Type: ChangeSet, Value: value}
}

// Delete creates a subtree-deletion change.
func Delete(path string) Change {
	return Change{Path: path, Type: ChangeDelete}
}

// ClearValue creates a scalar-clear change that preserves child nodes.
func ClearValue(path string) Change {
	return Change{Path: path, Type: ChangeClearValue}
}

func validateChanges(changes []Change) error {
	for i, change := range changes {
		if _, err := ParsePath(change.Path); err != nil {
			return fmt.Errorf("change %d: %w", i, err)
		}
		switch change.Type {
		case ChangeSet, ChangeDelete, ChangeClearValue:
		default:
			return fmt.Errorf("change %d: unsupported change type %d", i, change.Type)
		}
		if change.Type != ChangeSet && change.Value != nil {
			return fmt.Errorf("change %d: value is only allowed for Set", i)
		}
	}
	return nil
}
