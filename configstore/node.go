package configstore

import "maps"

// Node is an immutable node in the hierarchical configuration tree.
//
// A node may simultaneously contain a scalar value and child nodes. Instances
// returned by the store must not be modified; their unexported fields make that
// impossible from outside the package.
type Node struct {
	value    []byte
	hasValue bool
	children map[string]*Node
}

func newRootNode() *Node {
	return &Node{children: make(map[string]*Node)}
}

// Value returns a copy of the scalar stored at this node.
// The boolean reports whether a scalar value is present.
func (n *Node) Value() ([]byte, bool) {
	if n == nil || !n.hasValue {
		return nil, false
	}
	return cloneBytes(n.value), true
}

// Child returns the named child node.
func (n *Node) Child(name string) (*Node, bool) {
	if n == nil || n.children == nil {
		return nil, false
	}
	child, ok := n.children[name]
	return child, ok
}

// Children returns a copy of the child map. Node pointers remain immutable.
func (n *Node) Children() map[string]*Node {
	if n == nil || len(n.children) == 0 {
		return make(map[string]*Node)
	}
	return maps.Clone(n.children)
}

// Lookup traverses the given path segments and returns the resulting node.
func (n *Node) Lookup(parts []string) (*Node, bool) {
	current := n
	for _, part := range parts {
		if current == nil {
			return nil, false
		}
		current = current.children[part]
		if current == nil {
			return nil, false
		}
	}
	return current, true
}

// Get returns a copied scalar at the given path segments.
func (n *Node) Get(parts []string) ([]byte, bool) {
	node, ok := n.Lookup(parts)
	if !ok {
		return nil, false
	}
	return node.Value()
}

func cloneBytes(value []byte) []byte {
	if value == nil {
		return nil
	}
	copied := make([]byte, len(value))
	copy(copied, value)
	return copied
}

func cloneChildren(children map[string]*Node) map[string]*Node {
	copied := make(map[string]*Node, len(children))
	maps.Copy(copied, children)
	return copied
}

func nodeEncodedSize(node *Node) int64 {
	if node == nil {
		return 0
	}
	size := int64(1 + 4 + len(node.value) + 4)
	for name, child := range node.children {
		size += int64(4+len(name)) + nodeEncodedSize(child)
	}
	return size
}

func isEmptyNode(node *Node) bool {
	return node == nil || (!node.hasValue && len(node.children) == 0)
}

// applyChanges returns a new root after applying all changes. Existing snapshots
// and their nodes are never mutated.
func applyChanges(root *Node, changes []Change) (*Node, error) {
	current := root
	for _, change := range changes {
		parts, err := ParsePath(change.Path)
		if err != nil {
			return nil, err
		}
		switch change.Type {
		case ChangeSet:
			current = setPath(current, parts, change.Value)
		case ChangeClearValue:
			current = clearValuePath(current, parts)
		case ChangeDelete:
			current = deletePath(current, parts)
		default:
			return nil, ErrInvalidPath
		}
	}
	return current, nil
}

func setPath(root *Node, parts []string, value []byte) *Node {
	if len(parts) == 0 {
		return &Node{
			hasValue: true,
			value:    cloneBytes(value),
			children: cloneChildren(root.children),
		}
	}
	return setChild(root, parts, value)
}

func setChild(parent *Node, parts []string, value []byte) *Node {
	name := parts[0]
	oldChild := parent.children[name]

	if len(parts) == 1 {
		child := &Node{
			hasValue: true,
			value:    cloneBytes(value),
			children: make(map[string]*Node),
		}
		if oldChild != nil {
			child.children = cloneChildren(oldChild.children)
		}
		newChildren := cloneChildren(parent.children)
		newChildren[name] = child
		return &Node{
			hasValue: parent.hasValue,
			value:    parent.value,
			children: newChildren,
		}
	}

	var nextChild *Node
	if oldChild != nil {
		nextChild = setChild(oldChild, parts[1:], value)
	} else {
		nextChild = setChild(newRootNode(), parts[1:], value)
	}

	newChildren := cloneChildren(parent.children)
	newChildren[name] = nextChild
	return &Node{
		hasValue: parent.hasValue,
		value:    parent.value,
		children: newChildren,
	}
}

func clearValuePath(root *Node, parts []string) *Node {
	if len(parts) == 0 {
		return &Node{children: cloneChildren(root.children)}
	}
	return updateChild(root, parts, func(child *Node, rest []string) *Node {
		if len(rest) == 0 {
			return &Node{children: cloneChildren(child.children)}
		}
		return clearValuePath(child, rest)
	})
}

func deletePath(root *Node, parts []string) *Node {
	if len(parts) == 0 {
		return newRootNode()
	}

	name := parts[0]
	if len(parts) == 1 {
		if _, exists := root.children[name]; !exists {
			return root
		}
		newChildren := cloneChildren(root.children)
		delete(newChildren, name)
		return &Node{
			hasValue: root.hasValue,
			value:    root.value,
			children: newChildren,
		}
	}

	oldChild := root.children[name]
	if oldChild == nil {
		return root
	}
	updatedChild := deletePath(oldChild, parts[1:])
	newChildren := cloneChildren(root.children)
	if isEmptyNode(updatedChild) {
		delete(newChildren, name)
	} else {
		newChildren[name] = updatedChild
	}
	return &Node{
		hasValue: root.hasValue,
		value:    root.value,
		children: newChildren,
	}
}

func updateChild(parent *Node, parts []string, update func(*Node, []string) *Node) *Node {
	name := parts[0]
	oldChild := parent.children[name]
	if oldChild == nil {
		return parent
	}
	updatedChild := update(oldChild, parts[1:])
	newChildren := cloneChildren(parent.children)
	newChildren[name] = updatedChild
	return &Node{
		hasValue: parent.hasValue,
		value:    parent.value,
		children: newChildren,
	}
}

// diffChanges returns the atomic changes needed to make current equal target.
func diffChanges(current, target *Node, prefix []string) []Change {
	if current == nil {
		current = newRootNode()
	}
	if target == nil {
		target = newRootNode()
	}

	var changes []Change
	prefixPath := PathString(prefix)
	switch {
	case target.hasValue && (!current.hasValue || !bytesEqual(current.value, target.value)):
		changes = append(changes, Set(prefixPath, target.value))
	case !target.hasValue && current.hasValue:
		changes = append(changes, ClearValue(prefixPath))
	}

	names := make(map[string]struct{})
	for name := range current.children {
		names[name] = struct{}{}
	}
	for name := range target.children {
		names[name] = struct{}{}
	}

	sortedNames := make([]string, 0, len(names))
	for name := range names {
		sortedNames = append(sortedNames, name)
	}
	sortStrings(sortedNames)

	for _, name := range sortedNames {
		childPrefix := append(append([]string{}, prefix...), name)
		currentChild := current.children[name]
		targetChild := target.children[name]
		switch {
		case targetChild == nil:
			if currentChild != nil {
				changes = append(changes, Delete(PathString(childPrefix)))
			}
		case currentChild == nil:
			changes = append(changes, diffChanges(newRootNode(), targetChild, childPrefix)...)
		default:
			changes = append(changes, diffChanges(currentChild, targetChild, childPrefix)...)
		}
	}
	return changes
}

func bytesEqual(left, right []byte) bool {
	if len(left) != len(right) {
		return false
	}
	for i := range left {
		if left[i] != right[i] {
			return false
		}
	}
	return true
}

func sortStrings(values []string) {
	for i := 1; i < len(values); i++ {
		for j := i; j > 0 && values[j-1] > values[j]; j-- {
			values[j-1], values[j] = values[j], values[j-1]
		}
	}
}
