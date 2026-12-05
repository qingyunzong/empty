package ssa

import (
	"sort"
)

// FieldSet is a set of structured SSA field paths. The set is keyed by the
// canonical rendered path, while retaining the parsed structured representation.
type FieldSet struct {
	paths map[string]FieldPath
}

// NewFieldSet creates a FieldSet containing the supplied paths.
func NewFieldSet(paths ...FieldPath) *FieldSet {
	set := &FieldSet{paths: make(map[string]FieldPath)}
	for _, path := range paths {
		set.Add(path)
	}
	return set
}

// NewFieldSetFromStrings parses canonical path strings into a FieldSet.
func NewFieldSetFromStrings(paths ...string) (*FieldSet, error) {
	set := NewFieldSet()
	for _, text := range paths {
		path, err := ParsePath(text)
		if err != nil {
			return nil, err
		}
		set.Add(path)
	}
	return set, nil
}

// Union is the package-level form of FieldSet.Union.
func Union(left, right *FieldSet) *FieldSet {
	return left.Union(right)
}

// Intersection is the package-level form of FieldSet.Intersection.
func Intersection(left, right *FieldSet) *FieldSet {
	return left.Intersection(right)
}

// Difference is the package-level form of FieldSet.Difference.
func Difference(left, right *FieldSet) *FieldSet {
	return left.Difference(right)
}

// Contains reports whether set contains path.
func Contains(set *FieldSet, path FieldPath) bool {
	return set.Contains(path)
}

// Add inserts a path. It returns true when the set changed.
func (s *FieldSet) Add(path FieldPath) bool {
	if s == nil {
		return false
	}
	if s.paths == nil {
		s.paths = make(map[string]FieldPath)
	}
	key := path.String()
	if _, exists := s.paths[key]; exists {
		return false
	}
	s.paths[key] = path.Clone()
	return true
}

// AddString parses and inserts a path.
func (s *FieldSet) AddString(text string) error {
	path, err := ParsePath(text)
	if err != nil {
		return err
	}
	s.Add(path)
	return nil
}

// Remove removes a path. It returns true when the path was present.
func (s *FieldSet) Remove(path FieldPath) bool {
	if s == nil || s.paths == nil {
		return false
	}
	key := path.String()
	if _, exists := s.paths[key]; !exists {
		return false
	}
	delete(s.paths, key)
	return true
}

// Contains reports whether the exact structured path is in the set.
func (s *FieldSet) Contains(path FieldPath) bool {
	if s == nil || s.paths == nil {
		return false
	}
	_, exists := s.paths[path.String()]
	return exists
}

// ContainsString reports whether a canonical path string is in the set.
func (s *FieldSet) ContainsString(text string) bool {
	path, err := ParsePath(text)
	if err != nil {
		return false
	}
	return s.Contains(path)
}

// Len returns the number of paths.
func (s *FieldSet) Len() int {
	if s == nil || s.paths == nil {
		return 0
	}
	return len(s.paths)
}

// Paths returns all paths sorted by their canonical string representation.
func (s *FieldSet) Paths() []FieldPath {
	if s == nil || len(s.paths) == 0 {
		return nil
	}
	paths := make([]FieldPath, 0, len(s.paths))
	for _, path := range s.paths {
		paths = append(paths, path.Clone())
	}
	sort.Slice(paths, func(i, j int) bool {
		return paths[i].String() < paths[j].String()
	})
	return paths
}

// Strings returns all canonical path strings in sorted order.
func (s *FieldSet) Strings() []string {
	paths := s.Paths()
	result := make([]string, 0, len(paths))
	for _, path := range paths {
		result = append(result, path.String())
	}
	return result
}

// Clone returns a deep copy.
func (s *FieldSet) Clone() *FieldSet {
	if s == nil {
		return NewFieldSet()
	}
	clone := NewFieldSet()
	for key, path := range s.paths {
		clone.paths[key] = path.Clone()
	}
	return clone
}

// Union returns a new set containing paths present in either receiver or other.
func (s *FieldSet) Union(other *FieldSet) *FieldSet {
	result := s.Clone()
	if other == nil {
		return result
	}
	for key, path := range other.paths {
		result.paths[key] = path.Clone()
	}
	return result
}

// Intersection returns a new set containing paths present in both sets.
func (s *FieldSet) Intersection(other *FieldSet) *FieldSet {
	result := NewFieldSet()
	if s == nil || other == nil {
		return result
	}
	for key, path := range s.paths {
		if _, exists := other.paths[key]; exists {
			result.paths[key] = path.Clone()
		}
	}
	return result
}

// Difference returns a new set containing paths present in receiver but not other.
func (s *FieldSet) Difference(other *FieldSet) *FieldSet {
	result := NewFieldSet()
	if s == nil {
		return result
	}
	for key, path := range s.paths {
		if other == nil || !other.ContainsString(key) {
			result.paths[key] = path.Clone()
		}
	}
	return result
}

// Equal reports whether two sets contain exactly the same canonical paths.
func (s *FieldSet) Equal(other *FieldSet) bool {
	if s == nil || other == nil {
		return (s == nil || s.Len() == 0) && (other == nil || other.Len() == 0)
	}
	if len(s.paths) != len(other.paths) {
		return false
	}
	for key := range s.paths {
		if _, exists := other.paths[key]; !exists {
			return false
		}
	}
	return true
}

// HasAny reports whether at least one supplied path is contained.
func (s *FieldSet) HasAny(paths ...FieldPath) bool {
	for _, path := range paths {
		if s.Contains(path) {
			return true
		}
	}
	return false
}

// sortPathsForPrune orders deeper paths first so child values are removed
// before their enclosing key or field locators.
func sortPathsForPrune(paths []FieldPath) []FieldPath {
	result := append([]FieldPath{}, paths...)
	sort.SliceStable(result, func(i, j int) bool {
		if result[i].Depth() != result[j].Depth() {
			return result[i].Depth() > result[j].Depth()
		}
		return result[i].String() < result[j].String()
	})
	return result
}

// maximalUnsharedPaths returns paths that have no other path from the set as a
// prefix. Deleting such a root removes the complete dangling subtree once,
// which also avoids deleting associative-list key fields before their locator.
func maximalUnsharedPaths(set *FieldSet) []FieldPath {
	roots := make([]FieldPath, 0)
	for _, path := range set.Paths() {
		maximal := true
		for depth := 1; depth < path.Depth(); depth++ {
			if set.Contains(path[:depth]) {
				maximal = false
				break
			}
		}
		if maximal {
			roots = append(roots, path.Clone())
		}
	}
	return roots
}
