package projector

import "strings"

// CompareEvents gives a deterministic total order for projection selection.
// Causal clocks dominate; concurrent or equal clocks are tie-broken by the
// stable event coordinate.
func CompareEvents(a, b Event) int {
	switch CompareVectorClocks(a.Clock, b.Clock) {
	case ClockBefore:
		return -1
	case ClockAfter:
		return 1
	}
	if comparison := CompareCoordinate(a, b); comparison != 0 {
		return comparison
	}
	return strings.Compare(a.ID, b.ID)
}

// CompareCoordinate compares the stable (StreamID, EventSeq) coordinate.
func CompareCoordinate(a, b Event) int {
	if comparison := strings.Compare(a.StreamID, b.StreamID); comparison != 0 {
		return comparison
	}
	switch {
	case a.Seq < b.Seq:
		return -1
	case a.Seq > b.Seq:
		return 1
	default:
		return 0
	}
}

// DeterministicWinner resolves two conflicting events without dropping either
// from the event log. A causal successor wins; truly concurrent events use
// the lexicographically greater stable coordinate as the deterministic winner.
func DeterministicWinner(a, b Event) Event {
	switch CompareVectorClocks(a.Clock, b.Clock) {
	case ClockBefore:
		return b
	case ClockAfter:
		return a
	default:
		if CompareCoordinate(a, b) > 0 {
			return a
		}
		if CompareCoordinate(a, b) < 0 {
			return b
		}
		if strings.Compare(a.ID, b.ID) > 0 {
			return a
		}
		return b
	}
}

// SortEvents returns a deterministically ordered copy.
func SortEvents(events []Event) []Event {
	result := append([]Event(nil), events...)
	sortEvents(result)
	return result
}

func sortEvents(events []Event) {
	for i := 1; i < len(events); i++ {
		for j := i; j > 0 && CompareEvents(events[j-1], events[j]) > 0; j-- {
			events[j-1], events[j] = events[j], events[j-1]
		}
	}
}
