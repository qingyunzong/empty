package babel

// SeqNo is the 16-bit sequence number used by Babel.  All comparisons in this
// package use the serial-number arithmetic from RFC 8966 (and RFC 1982).
type SeqNo = uint16

const (
	seqNoModulus = 1 << 16
	seqNoHalf    = seqNoModulus / 2
)

// SeqNoLess reports whether a is strictly older than b modulo 2^16.
func SeqNoLess(a, b SeqNo) bool {
	d := uint16(b - a)
	return d != 0 && uint32(d) < seqNoHalf
}

// SeqNoGreater reports whether a is strictly newer than b modulo 2^16.
func SeqNoGreater(a, b SeqNo) bool {
	return SeqNoLess(b, a)
}

// SeqNoEqual is equality modulo 2^16.
func SeqNoEqual(a, b SeqNo) bool {
	return a == b
}

// SeqNoAdd adds n modulo 2^16.
func SeqNoAdd(s SeqNo, n int) SeqNo {
	return SeqNo((uint32(s) + uint32(n)) & (seqNoModulus - 1))
}

// SeqNoDiff returns b-a modulo 2^16.
func SeqNoDiff(a, b SeqNo) uint16 {
	return b - a
}

// Distance is a Babel feasibility distance: a sequence number and a metric.
// Metrics use 0xffff as infinity.
type Distance struct {
	SeqNo  SeqNo
	Metric uint16
}

// Better reports whether d is strictly better than other.  A distance with a
// newer sequence number is better even if its metric is larger; for equal
// sequence numbers the smaller metric wins.  Retractions (infinite metrics)
// are not considered better than any finite distance.
func (d Distance) Better(other Distance) bool {
	if d.Metric == Infinity {
		return false
	}
	if SeqNoGreater(d.SeqNo, other.SeqNo) {
		return true
	}
	if SeqNoLess(d.SeqNo, other.SeqNo) {
		return false
	}
	return d.Metric < other.Metric
}

// Feasible reports whether an advertised distance satisfies Babel's strict
// feasibility condition with respect to this feasibility distance.
func (d Distance) Feasible(advertised Distance) bool {
	if advertised.Metric == Infinity {
		return true
	}
	if SeqNoGreater(advertised.SeqNo, d.SeqNo) {
		return true
	}
	if SeqNoLess(advertised.SeqNo, d.SeqNo) {
		return false
	}
	return advertised.Metric < d.Metric
}
