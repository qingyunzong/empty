package binlog

import "testing"

func FuzzDecoderNoPanic(f *testing.F) {
	f.Add(buildValidStream(f), 1)
	f.Add(buildValidStream(f), 13)
	f.Add([]byte{}, 1)
	f.Add([]byte{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18}, 1)
	f.Fuzz(func(t *testing.T, data []byte, chunk int) {
		if chunk <= 0 {
			chunk = 1
		}
		d := NewDecoder()
		for off := 0; off < len(data); {
			end := off + chunk
			if end > len(data) {
				end = len(data)
			}
			events, err := d.Feed(data[off:end])
			for _, ev := range events {
				h := ev.GetHeader()
				if h.Size != uint32(len(ev.RawBytes())) {
					t.Fatalf("raw length %d != header size %d", len(ev.RawBytes()), h.Size)
				}
				switch e := ev.(type) {
				case *RowsEvent:
					for _, row := range e.Rows {
						_ = row.Columns
					}
					for _, row := range e.Updates {
						_ = row.Before.Columns
						_ = row.After.Columns
					}
				case *TableMapEvent:
					_ = e.Columns
				}
			}
			if err != nil {
				break
			}
			off = end
		}
	})
}

func TestConcurrentIndependentDecoders(t *testing.T) {
	data := buildValidStream(t)
	const workers = 8
	const rounds = 40
	errs := make(chan error, workers)
	for w := 0; w < workers; w++ {
		go func(worker int) {
			for i := 0; i < rounds; i++ {
				d := NewDecoder()
				chunk := 1 + (worker+i)%31
				var n int
				for off := 0; off < len(data); {
					end := off + chunk
					if end > len(data) {
						end = len(data)
					}
					events, err := d.Feed(data[off:end])
					if err != nil {
						errs <- err
						return
					}
					n += len(events)
					off = end
				}
				if n != 6 {
					errs <- errEventCount(n)
					return
				}
			}
			errs <- nil
		}(w)
	}
	for i := 0; i < workers; i++ {
		if err := <-errs; err != nil {
			t.Fatal(err)
		}
	}
}

type errEventCount int

func (e errEventCount) Error() string {
	return "unexpected event count"
}
