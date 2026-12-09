package rfb

// Parse is a convenience wrapper that feeds an entire, complete byte sequence
// into a fresh decoder and returns the emitted events. Use NewDecoder and Feed
// directly for incremental, long-lived streams.
func Parse(cfg Config, data []byte) ([]Event, error) {
	dec, err := NewDecoder(cfg)
	if err != nil {
		return nil, err
	}
	events, err := dec.Feed(data)
	if err != nil {
		return events, err
	}
	if err := dec.End(); err != nil {
		return events, err
	}
	return events, nil
}
