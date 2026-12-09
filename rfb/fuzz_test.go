package rfb

import "testing"

// FuzzDecoder feeds arbitrary bytes in two segmentations and asserts the
// decoder never panics, never retains beyond MaxBuffered, and that successful
// parses are segmentation-independent.
func FuzzDecoder(f *testing.F) {
	cfg := testConfig()
	seeds := [][]byte{
		buildRawMessage(),
		buildCopyRectMessage(),
		buildRREMessage(),
		buildHextileMessage(),
		buildColourMapMessage(),
		{0, 0, 0, 0},
		{1, 0, 0, 0, 0, 1},
		{},
	}
	for _, s := range seeds {
		f.Add(s)
	}

	f.Fuzz(func(t *testing.T, data []byte) {
		whole, wholeParseErr := safeParse(cfg, data)
		wholeEndErr := safeEnd(cfg, data)
		wholeErr := wholeParseErr
		if wholeErr == nil {
			wholeErr = wholeEndErr
		}

		dec, err := NewDecoder(cfg)
		if err != nil {
			t.Fatal(err)
		}
		var segmented []Event
		for i := range data {
			ev, ferr := dec.Feed(data[i : i+1])
			if ferr != nil {
				break
			}
			segmented = append(segmented, ev...)
			if dec.Buffered() > int(cfg.MaxBuffered) {
				t.Fatalf("buffered %d exceeds cap %d", dec.Buffered(), cfg.MaxBuffered)
			}
		}
		var segErr error
		if dec.hardErr != nil {
			segErr = dec.hardErr
		} else {
			segErr = dec.End()
		}

		if (wholeErr == nil) != (segErr == nil) {
			t.Fatalf("error divergence: whole=%v segmented=%v", wholeErr, segErr)
		}
		if wholeErr == nil {
			if len(segmented) != len(whole) {
				t.Fatalf("event count divergence: whole=%d segmented=%d", len(whole), len(segmented))
			}
			for i := range whole {
				if i >= len(segmented) || eventKey(whole[i]) != eventKey(segmented[i]) {
					t.Fatalf("event %d divergence", i)
				}
			}
		}
	})
}

func safeParse(cfg Config, data []byte) (evs []Event, err error) {
	defer func() {
		if r := recover(); r != nil {
			t := r
			err = &panicError{detail: t}
		}
	}()
	return Parse(cfg, data)
}

func safeEnd(cfg Config, data []byte) (err error) {
	defer func() {
		if r := recover(); r != nil {
			err = &panicError{detail: r}
		}
	}()
	dec, err := NewDecoder(cfg)
	if err != nil {
		return err
	}
	if _, err = dec.Feed(data); err != nil {
		return err
	}
	return dec.End()
}

type panicError struct{ detail any }

func (e *panicError) Error() string { return "rfb fuzz: recovered panic" }
