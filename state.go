package segmentpool

// State is the on-disk lifecycle label of a pool file. States are encoded in
// the file name while the file lives in the isolated .pool directory. A
// published segment is not a pool state; it lives in the segments directory
// and is named only by its sequence number.
type State string

const (
	// StateWarming marks a spare that is being allocated, zero-filled, stamped
	// and fsynced. A warming file is never eligible for rollover and is
	// removed by startup recovery.
	StateWarming State = "warming"

	// StateReady marks a fully prepared, fsynced spare that is eligible for
	// instant rename-based rollover.
	StateReady State = "ready"
)

// Valid reports whether s is a pool state label.
func (s State) Valid() bool {
	return s == StateWarming || s == StateReady
}

// String implements fmt.Stringer.
func (s State) String() string { return string(s) }
