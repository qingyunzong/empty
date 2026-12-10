package msrp

import "testing"

func FuzzDecoder(f *testing.F) {
	f.Add([]byte("MSRP tx SEND\r\nMessage-ID: m\r\nByte-Range: 1-3/3\r\n\r\nabc-------tx$\r\n"))
	f.Add([]byte("MSRP tx SEND\r\nMessage-ID: m\r\nByte-Range: 1-5/5\r\n\r\n-----tx-------tx$\r\n"))
	f.Add([]byte("\x00\r\n\r\n"))

	f.Fuzz(func(t *testing.T, input []byte) {
		wholeDecoder := NewDecoder(DefaultLimits())
		wholeFrames, wholeErr := wholeDecoder.Feed(input)

		streamDecoder := NewDecoder(DefaultLimits())
		var streamFrames []*Frame
		var streamErr error
		for index := 0; index < len(input); index++ {
			frames, err := streamDecoder.Feed(input[index : index+1])
			if err != nil {
				streamErr = err
				break
			}
			streamFrames = append(streamFrames, frames...)
		}

		if (wholeErr == nil) != (streamErr == nil) {
			t.Fatalf("error mismatch: whole=%v stream=%v", wholeErr, streamErr)
		}
		if wholeErr == nil && len(wholeFrames) != len(streamFrames) {
			t.Fatalf("frame count mismatch: %d != %d", len(wholeFrames), len(streamFrames))
		}
		if wholeErr == nil {
			for index := range wholeFrames {
				if !framesEqual(wholeFrames[index], streamFrames[index]) {
					t.Fatalf("frame %d mismatch", index)
				}
			}
		}
	})
}
