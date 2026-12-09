package mvccwatermark

import "errors"

// RecoveryState is the result of opening a durable cleanup landmark after a
// process restart or crash.
type RecoveryState struct {
	// Store is the opened landmark store, ready to persist the next epoch.
	Store *LandmarkStore

	// Found reports whether a previous landmark file existed.
	Found bool

	// Landmark is the loaded durable boundary when Found is true.
	Landmark Landmark

	// Watermark is a conservative cleanup bound for the first recovery sweep.
	Watermark Seq
}

// Recover opens path and combines the durable landmark with a fresh registry.
// A missing landmark is not an error; recovery then uses the current registry
// watermark (usually NoWatermark for a newly started process).
func Recover(path string, registry *Registry) (*RecoveryState, error) {
	if registry == nil {
		registry = NewRegistry()
	}
	store, err := NewLandmarkStore(path)
	if err != nil {
		return nil, err
	}

	state := &RecoveryState{
		Store:     store,
		Watermark: registry.Watermark(),
	}

	landmark, err := store.Load()
	if err == nil {
		state.Found = true
		state.Landmark = landmark
		state.Watermark = RecoveryWatermark(landmark, registry)
		return state, nil
	}
	if errors.Is(err, ErrLandmarkNotFound) {
		return state, nil
	}
	return nil, err
}
