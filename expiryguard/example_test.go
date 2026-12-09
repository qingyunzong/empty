package expiryguard_test

import (
	"context"
	"fmt"
	"os"
	"time"

	"prescreen.local/ps-28ebbc6b6b/expiryguard"
)

func ExampleOpen() {
	dir, err := os.MkdirTemp("", "expiryguard-example-*")
	if err != nil {
		panic(err)
	}
	defer os.RemoveAll(dir)

	db, err := expiryguard.Open(expiryguard.Options{Dir: dir})
	if err != nil {
		panic(err)
	}
	defer db.Close()

	if _, err := db.Put("user:42", []byte("active-value"), time.Minute); err != nil {
		panic(err)
	}
	value, err := db.Get("user:42")
	fmt.Printf("%s visible=%v\n", value, err == nil)

	if _, err := db.Cleanup(context.Background()); err != nil {
		panic(err)
	}

	// Output: active-value visible=true
}
