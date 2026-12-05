// Package gtidset implements parsing, normalization and set algebra for MySQL
// global transaction identifier sets.
package gtidset

import (
	"bytes"
	"encoding/hex"
	"errors"
	"fmt"
	"math"
	"sort"
	"strconv"
	"strings"
)

const (
	// MinSequence is the smallest valid MySQL GTID sequence number.
	MinSequence int64 = 1
	// MaxSequence is the largest valid MySQL GTID sequence number.
	MaxSequence int64 = math.MaxInt64
)

var (
	// ErrInvalidUUID indicates that a UUID is not a 128-bit hexadecimal UUID.
	ErrInvalidUUID = errors.New("gtidset: invalid UUID")
	// ErrInvalidSyntax indicates that a Gtid_set text is malformed.
	ErrInvalidSyntax = errors.New("gtidset: invalid GTID set syntax")
	// ErrEmptyInterval indicates that an interval specification is empty.
	ErrEmptyInterval = errors.New("gtidset: empty GTID interval")
	// ErrReversedInterval indicates that an interval starts after its end.
	ErrReversedInterval = errors.New("gtidset: reversed GTID interval")
	// ErrSequenceOutOfRange indicates that a sequence is outside [1, MaxInt64].
	ErrSequenceOutOfRange = errors.New("gtidset: GTID sequence out of range")
	// ErrNilSet indicates that a nil set was used where a non-nil set is required.
	ErrNilSet = errors.New("gtidset: nil GtidSet")
)

// UUID is a 128-bit MySQL server UUID stored in network/byte order.
type UUID [16]byte

// ParseUUID parses a canonical dashed UUID or a 32-character hexadecimal UUID.
// Hexadecimal letters are accepted in either case.
func ParseUUID(text string) (UUID, error) {
	text = strings.TrimSpace(text)
	hexText := text
	if len(text) == 36 {
		for _, dashPosition := range []int{8, 13, 18, 23} {
			if text[dashPosition] != '-' {
				return UUID{}, fmt.Errorf("%w: malformed dashed UUID %q", ErrInvalidUUID, text)
			}
		}
		hexText = strings.ReplaceAll(text, "-", "")
	} else if len(text) != 32 {
		return UUID{}, fmt.Errorf("%w: expected 32 hex digits or canonical UUID, got %d characters", ErrInvalidUUID, len(text))
	}

	var value UUID
	if _, err := hex.Decode(value[:], []byte(hexText)); err != nil {
		return UUID{}, fmt.Errorf("%w: %q: %v", ErrInvalidUUID, text, err)
	}
	return value, nil
}

// MustParseUUID parses a UUID or panics. It is intended for tests and static
// configuration where the input is known to be valid.
func MustParseUUID(text string) UUID {
	value, err := ParseUUID(text)
	if err != nil {
		panic(err)
	}
	return value
}

// String returns the canonical lowercase dashed representation.
func (u UUID) String() string {
	encoded := hex.EncodeToString(u[:])
	return fmt.Sprintf("%s-%s-%s-%s-%s",
		encoded[0:8], encoded[8:12], encoded[12:16], encoded[16:20], encoded[20:32])
}

// Compare orders UUIDs by their raw 128-bit byte order.
func (u UUID) Compare(other UUID) int {
	return bytes.Compare(u[:], other[:])
}

// IsZero reports whether the UUID is the all-zero value.
func (u UUID) IsZero() bool {
	return u == UUID{}
}

// GTID is one global transaction identifier: a server UUID and sequence number.
type GTID struct {
	UUID     UUID
	Sequence int64
}

// ParseGTID parses a single canonical GTID in the form uuid:sequence.
func ParseGTID(text string) (GTID, error) {
	text = strings.TrimSpace(text)
	parts := strings.Split(text, ":")
	if len(parts) != 2 || parts[0] == "" || parts[1] == "" {
		return GTID{}, fmt.Errorf("%w: expected uuid:sequence, got %q", ErrInvalidSyntax, text)
	}
	uuidValue, err := ParseUUID(parts[0])
	if err != nil {
		return GTID{}, err
	}
	sequence, err := ParseSequence(parts[1])
	if err != nil {
		return GTID{}, err
	}
	return GTID{UUID: uuidValue, Sequence: sequence}, nil
}

// MustParseGTID parses a GTID or panics.
func MustParseGTID(text string) GTID {
	value, err := ParseGTID(text)
	if err != nil {
		panic(err)
	}
	return value
}

// String returns the canonical GTID representation.
func (g GTID) String() string {
	return g.UUID.String() + ":" + strconv.FormatInt(g.Sequence, 10)
}

// Interval is an inclusive sequence-number interval [Start, End].
type Interval struct {
	Start int64
	End   int64
}

// ParseInterval parses "n" or "start-end".
func ParseInterval(text string) (Interval, error) {
	text = strings.TrimSpace(text)
	if text == "" {
		return Interval{}, fmt.Errorf("%w: empty interval", ErrEmptyInterval)
	}

	parts := strings.Split(text, "-")
	switch len(parts) {
	case 1:
		sequence, err := ParseSequence(strings.TrimSpace(parts[0]))
		if err != nil {
			return Interval{}, err
		}
		return Interval{Start: sequence, End: sequence}, nil
	case 2:
		start, err := ParseSequence(strings.TrimSpace(parts[0]))
		if err != nil {
			return Interval{}, err
		}
		end, err := ParseSequence(strings.TrimSpace(parts[1]))
		if err != nil {
			return Interval{}, err
		}
		if start > end {
			return Interval{}, fmt.Errorf("%w: %d-%d", ErrReversedInterval, start, end)
		}
		return Interval{Start: start, End: end}, nil
	default:
		return Interval{}, fmt.Errorf("%w: malformed interval %q", ErrInvalidSyntax, text)
	}
}

// ParseSequence parses and validates one MySQL sequence number.
func ParseSequence(text string) (int64, error) {
	text = strings.TrimSpace(text)
	if text == "" {
		return 0, fmt.Errorf("%w: empty sequence", ErrEmptyInterval)
	}
	sequence, err := strconv.ParseInt(text, 10, 64)
	if err != nil {
		return 0, fmt.Errorf("%w: %q: %v", ErrSequenceOutOfRange, text, err)
	}
	if sequence < MinSequence || sequence > MaxSequence {
		return 0, fmt.Errorf("%w: %d is outside [%d, %d]", ErrSequenceOutOfRange, sequence, MinSequence, MaxSequence)
	}
	return sequence, nil
}

// GtidSet is a normalized collection of UUID-to-intervals mappings.
// Intervals for each UUID are sorted, disjoint and merged when overlapping
// or directly adjacent.
type GtidSet struct {
	groups map[UUID][]Interval
}

// New returns an empty GtidSet.
func New() *GtidSet {
	return &GtidSet{groups: make(map[UUID][]Interval)}
}

// Parse parses a MySQL Gtid_set such as
// "uuid1:1-5:6-10,uuid2:7". UUIDs and hexadecimal letters are case-insensitive.
func Parse(text string) (*GtidSet, error) {
	trimmed := strings.TrimSpace(text)
	if trimmed == "" {
		return nil, fmt.Errorf("%w: empty GTID set", ErrInvalidSyntax)
	}

	set := New()
	for _, groupText := range strings.Split(trimmed, ",") {
		groupText = strings.TrimSpace(groupText)
		if groupText == "" {
			return nil, fmt.Errorf("%w: empty UUID group", ErrInvalidSyntax)
		}

		separator := strings.IndexByte(groupText, ':')
		if separator <= 0 || separator == len(groupText)-1 {
			return nil, fmt.Errorf("%w: expected uuid:interval-list in %q", ErrInvalidSyntax, groupText)
		}

		uuidValue, err := ParseUUID(groupText[:separator])
		if err != nil {
			return nil, err
		}

		tokens := strings.Split(groupText[separator+1:], ":")
		intervals := make([]Interval, 0, len(tokens))
		for _, token := range tokens {
			interval, err := ParseInterval(token)
			if err != nil {
				return nil, fmt.Errorf("gtidset: UUID %s: %w", uuidValue, err)
			}
			intervals = append(intervals, interval)
		}

		merged, err := normalizeIntervals(append(set.groups[uuidValue], intervals...))
		if err != nil {
			return nil, fmt.Errorf("gtidset: UUID %s: %w", uuidValue, err)
		}
		set.groups[uuidValue] = merged
	}
	return set, nil
}

// MustParse parses a Gtid_set or panics.
func MustParse(text string) *GtidSet {
	set, err := Parse(text)
	if err != nil {
		panic(err)
	}
	return set
}

// FromGTIDs builds a normalized set from individual GTIDs.
func FromGTIDs(gtids ...GTID) *GtidSet {
	set := New()
	for _, gtid := range gtids {
		_ = set.AddGTID(gtid)
	}
	return set
}

// String returns the canonical normalized representation. UUID groups are
// emitted in raw UUID byte order and intervals are merged.
func (s *GtidSet) String() string {
	if s == nil || len(s.groups) == 0 {
		return ""
	}

	var builder strings.Builder
	for groupIndex, uuidValue := range s.UUIDs() {
		if groupIndex > 0 {
			builder.WriteByte(',')
		}
		builder.WriteString(uuidValue.String())
		for _, interval := range s.groups[uuidValue] {
			builder.WriteByte(':')
			builder.WriteString(strconv.FormatInt(interval.Start, 10))
			if interval.End != interval.Start {
				builder.WriteByte('-')
				builder.WriteString(strconv.FormatInt(interval.End, 10))
			}
		}
	}
	return builder.String()
}

// UUIDs returns all UUIDs in raw byte order.
func (s *GtidSet) UUIDs() []UUID {
	if s == nil {
		return nil
	}
	uuids := make([]UUID, 0, len(s.groups))
	for uuidValue := range s.groups {
		uuids = append(uuids, uuidValue)
	}
	sort.Slice(uuids, func(i, j int) bool {
		return uuids[i].Compare(uuids[j]) < 0
	})
	return uuids
}

// Intervals returns a defensive copy of the normalized intervals for a UUID.
func (s *GtidSet) Intervals(uuidValue UUID) []Interval {
	if s == nil {
		return nil
	}
	intervals := s.groups[uuidValue]
	if intervals == nil {
		return nil
	}
	return append([]Interval(nil), intervals...)
}

// HasUUID reports whether the set contains the UUID.
func (s *GtidSet) HasUUID(uuidValue UUID) bool {
	return s != nil && len(s.groups[uuidValue]) > 0
}

// Empty reports whether the set contains no GTIDs.
func (s *GtidSet) Empty() bool {
	return s == nil || len(s.groups) == 0
}

// Clone returns a deep copy.
func (s *GtidSet) Clone() *GtidSet {
	clone := New()
	if s == nil {
		return clone
	}
	for uuidValue, intervals := range s.groups {
		clone.groups[uuidValue] = append([]Interval(nil), intervals...)
	}
	return clone
}

// Contains reports whether uuid:sequence is present.
func (s *GtidSet) Contains(uuidValue UUID, sequence int64) bool {
	if s == nil || sequence < MinSequence || sequence > MaxSequence {
		return false
	}
	intervals := s.groups[uuidValue]
	index := sort.Search(len(intervals), func(i int) bool {
		return intervals[i].End >= sequence
	})
	return index < len(intervals) && intervals[index].Start <= sequence
}

// ContainsGTID reports whether one GTID is present.
func (s *GtidSet) ContainsGTID(gtid GTID) bool {
	return s.Contains(gtid.UUID, gtid.Sequence)
}

// AddGTID adds one GTID and normalizes the affected interval.
func (s *GtidSet) AddGTID(gtid GTID) error {
	if s == nil {
		return ErrNilSet
	}
	if gtid.Sequence < MinSequence || gtid.Sequence > MaxSequence {
		return fmt.Errorf("%w: %d", ErrSequenceOutOfRange, gtid.Sequence)
	}
	if s.groups == nil {
		s.groups = make(map[UUID][]Interval)
	}
	s.groups[gtid.UUID] = mergeIntervals(s.groups[gtid.UUID], []Interval{{Start: gtid.Sequence, End: gtid.Sequence}})
	return nil
}

// Add merges all GTIDs from other into s and returns s for chaining.
// The receiver is mutated; use Union for an immutable-style result.
func (s *GtidSet) Add(other *GtidSet) *GtidSet {
	if s == nil {
		return nil
	}
	if s.groups == nil {
		s.groups = make(map[UUID][]Interval)
	}
	if other == nil {
		return s
	}
	for uuidValue, incoming := range other.groups {
		s.groups[uuidValue] = mergeIntervals(s.groups[uuidValue], incoming)
	}
	return s
}

// Subtract removes all GTIDs in other from s and returns s for chaining.
// The receiver is mutated; use Difference for an immutable-style result.
func (s *GtidSet) Subtract(other *GtidSet) *GtidSet {
	if s == nil {
		return nil
	}
	if other == nil {
		return s
	}
	for uuidValue, base := range s.groups {
		removals := other.groups[uuidValue]
		if len(removals) == 0 {
			continue
		}
		remaining := subtractIntervals(base, removals)
		if len(remaining) == 0 {
			delete(s.groups, uuidValue)
		} else {
			s.groups[uuidValue] = remaining
		}
	}
	return s
}

// Union returns a new set containing s ∪ other.
func (s *GtidSet) Union(other *GtidSet) *GtidSet {
	return s.Clone().Add(other)
}

// Intersect returns a new set containing s ∩ other.
func (s *GtidSet) Intersect(other *GtidSet) *GtidSet {
	result := New()
	if s == nil || other == nil {
		return result
	}
	for uuidValue, left := range s.groups {
		right := other.groups[uuidValue]
		if len(right) == 0 {
			continue
		}
		common := intersectIntervals(left, right)
		if len(common) > 0 {
			result.groups[uuidValue] = common
		}
	}
	return result
}

// Difference returns a new set containing s \ other.
func (s *GtidSet) Difference(other *GtidSet) *GtidSet {
	return s.Clone().Subtract(other)
}

// SubsetOf reports whether every GTID in s is also in other.
// The empty set is a subset of every set.
func (s *GtidSet) SubsetOf(other *GtidSet) bool {
	if s == nil || len(s.groups) == 0 {
		return true
	}
	if other == nil || len(other.groups) == 0 {
		return false
	}
	for uuidValue, inner := range s.groups {
		if !coversIntervals(other.groups[uuidValue], inner) {
			return false
		}
	}
	return true
}

// Equal reports whether two sets contain exactly the same GTIDs.
func (s *GtidSet) Equal(other *GtidSet) bool {
	return s.SubsetOf(other) && other.SubsetOf(s)
}

func normalizeIntervals(intervals []Interval) ([]Interval, error) {
	if len(intervals) == 0 {
		return nil, nil
	}

	for _, interval := range intervals {
		if interval.Start < MinSequence || interval.End > MaxSequence || interval.Start > interval.End {
			return nil, fmt.Errorf("%w: %d-%d", ErrSequenceOutOfRange, interval.Start, interval.End)
		}
	}

	sorted := append([]Interval(nil), intervals...)
	sort.SliceStable(sorted, func(i, j int) bool {
		if sorted[i].Start != sorted[j].Start {
			return sorted[i].Start < sorted[j].Start
		}
		return sorted[i].End < sorted[j].End
	})

	merged := make([]Interval, 0, len(sorted))
	for _, interval := range sorted {
		if len(merged) == 0 {
			merged = append(merged, interval)
			continue
		}
		last := &merged[len(merged)-1]
		switch {
		case interval.Start <= last.End:
			if interval.End > last.End {
				last.End = interval.End
			}
		case last.End < MaxSequence && interval.Start == last.End+1:
			if interval.End > last.End {
				last.End = interval.End
			}
		default:
			merged = append(merged, interval)
		}
	}
	return merged, nil
}

func mergeIntervals(left, right []Interval) []Interval {
	combined := make([]Interval, 0, len(left)+len(right))
	combined = append(combined, left...)
	combined = append(combined, right...)
	merged, err := normalizeIntervals(combined)
	if err != nil {
		panic(fmt.Sprintf("gtidset: internal invariant violation: %v", err))
	}
	return merged
}

func subtractIntervals(base, removals []Interval) []Interval {
	var result []Interval
	for _, current := range base {
		position := current.Start
		finished := false

		for _, removed := range removals {
			if removed.End < position {
				continue
			}
			if removed.Start > current.End {
				break
			}

			if removed.Start > position {
				result = append(result, Interval{Start: position, End: removed.Start - 1})
			}
			if removed.End >= current.End {
				finished = true
				break
			}
			position = removed.End + 1
			if position > current.End {
				finished = true
				break
			}
		}

		if !finished && position <= current.End {
			result = append(result, Interval{Start: position, End: current.End})
		}
	}
	return result
}

func intersectIntervals(left, right []Interval) []Interval {
	var result []Interval
	for _, a := range left {
		for _, b := range right {
			if b.End < a.Start {
				continue
			}
			if b.Start > a.End {
				break
			}
			start := a.Start
			if b.Start > start {
				start = b.Start
			}
			end := a.End
			if b.End < end {
				end = b.End
			}
			result = append(result, Interval{Start: start, End: end})
		}
	}
	merged, err := normalizeIntervals(result)
	if err != nil {
		panic(fmt.Sprintf("gtidset: internal invariant violation: %v", err))
	}
	return merged
}

func coversIntervals(outer, inner []Interval) bool {
	outerIndex := 0
	for _, required := range inner {
		for outerIndex < len(outer) && outer[outerIndex].End < required.Start {
			outerIndex++
		}
		if outerIndex >= len(outer) {
			return false
		}
		candidate := outer[outerIndex]
		if candidate.Start > required.Start || candidate.End < required.End {
			return false
		}
	}
	return true
}
