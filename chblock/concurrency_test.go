package chblock_test

import (
	"bytes"
	"sync"
	"testing"

	ch "prescreen.local/ps-ae45395211/chblock"
)

func TestConcurrentStreamingRace(t *testing.T) {
	nativeData, err := ch.EncodeNative(sampleBlock())
	if err != nil {
		t.Fatal(err)
	}
	schema := schemaFromBlock(sampleBlock())
	rowData, err := ch.EncodeRowBinary(sampleBlock())
	if err != nil {
		t.Fatal(err)
	}
	malformed := [][]byte{
		bytes.Repeat([]byte{0xff}, 11),
		append(bytes.Repeat([]byte{0xff}, 9), 0x02),
		{0x01, 0x03, 'x', 0x06, 'U', 'I', 'N', 'V', 'A', 'L'},
		{0x01, 0x01, 0x01, 'a', 0x15, 0, 0, 0, 0, 0, 0, 0, 0},
	}
	safeOptions := []ch.Option{
		ch.WithMemoryBudget(1 << 20),
		ch.WithMaxRows(128),
		ch.WithMaxColumns(16),
		ch.WithMaxDictionarySize(128),
		ch.WithMaxArrayElements(256),
		ch.WithReaderBufferSize(64),
	}

	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 32; goroutine++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for iteration := 0; iteration < 25; iteration++ {
				block, err := ch.DecodeNative(bytes.NewReader(nativeData), ch.WithMemoryBudget(64<<20))
				if err != nil {
					t.Errorf("goroutine %d native: %v", id, err)
					return
				}
				if block.Rows != 3 || len(block.Columns) != 7 {
					t.Errorf("goroutine %d bad native shape", id)
					return
				}
				if _, err := ch.DecodeNative(&ch.OneByteReader{R: bytes.NewReader(nativeData)}, ch.WithMemoryBudget(64<<20)); err != nil {
					t.Errorf("goroutine %d one-byte native: %v", id, err)
					return
				}
				if _, err := ch.DecodeRowBinary(bytes.NewReader(rowData), schema, ch.WithMemoryBudget(64<<20)); err != nil {
					t.Errorf("goroutine %d rowbinary: %v", id, err)
					return
				}
				for _, bad := range malformed {
					_, _ = ch.DecodeNative(bytes.NewReader(bad), safeOptions...)
					_, _ = ch.DecodeRowBinary(bytes.NewReader(bad), schema, safeOptions...)
					_, _ = ch.DecodeNative(&ch.OneByteReader{R: bytes.NewReader(bad)}, safeOptions...)
				}
			}
		}(goroutine)
	}
	wg.Wait()
}

func TestIndependentConfigValuesDoNotShareState(t *testing.T) {
	data, err := ch.EncodeNative(sampleBlock())
	if err != nil {
		t.Fatal(err)
	}
	cfg1 := ch.DefaultConfig()
	cfg1.MemoryBudget = 1 << 20
	cfg2 := ch.DefaultConfig()
	cfg2.MemoryBudget = 64 << 20

	for i := 0; i < 100; i++ {
		if _, err := ch.DecodeNativeWithConfig(bytes.NewReader(data), cfg1, false); err != nil {
			t.Fatalf("small config decode failed: %v", err)
		}
		if _, err := ch.DecodeNativeWithConfig(bytes.NewReader(data), cfg2, false); err != nil {
			t.Fatalf("large config decode failed: %v", err)
		}
	}
}
