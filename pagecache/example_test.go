package pagecache_test

import (
	"context"
	"encoding/binary"
	"fmt"
	"os"
	"path/filepath"

	"prescreen.local/ps-ed94c54494/pagecache"
)

func Example() {
	dir, err := os.MkdirTemp("", "pagecache-example")
	if err != nil {
		fmt.Println("tmp:", err)
		return
	}
	defer os.RemoveAll(dir)

	cache, err := pagecache.Open(filepath.Join(dir, "db"), pagecache.Options{
		PageSize: 4096,
		Capacity: 1000,
		Loader: func(id uint64, dst []byte) error {
			// Plug in your own backing-store read here. A nil loader
			// materializes missing pages as zero-filled.
			return nil
		},
	})
	if err != nil {
		fmt.Println("open:", err)
		return
	}

	ctx := context.Background()
	page, err := cache.Get(ctx, 42)
	if err != nil {
		fmt.Println("get:", err)
		return
	}
	lsn, err := cache.Update(ctx, page, func(data []byte) error {
		binary.LittleEndian.PutUint64(data, 1234)
		return nil
	})
	if err != nil {
		fmt.Println("update:", err)
		return
	}
	page.Unpin()

	// Wait for the update to reach both the fsynced WAL and the data file.
	if err := cache.Sync(ctx); err != nil {
		fmt.Println("sync:", err)
		return
	}
	if err := cache.Close(); err != nil {
		fmt.Println("close:", err)
		return
	}

	reopened, err := pagecache.Open(filepath.Join(dir, "db"), pagecache.Options{})
	if err != nil {
		fmt.Println("reopen:", err)
		return
	}
	defer reopened.Close()

	back, err := reopened.Get(ctx, 42)
	if err != nil {
		fmt.Println("reget:", err)
		return
	}
	fmt.Printf("lsn=%d value=%d\n", lsn, binary.LittleEndian.Uint64(back.Data()))
	back.Unpin()
	// Output: lsn=1 value=1234
}
