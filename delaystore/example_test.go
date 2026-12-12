package delaystore_test

import (
	"fmt"
	"os"
	"time"

	"prescreen.local/ps-19d565441d/delaystore"
)

func Example() {
	dir, _ := os.MkdirTemp("", "delaystore")
	defer os.RemoveAll(dir)

	s, _ := delaystore.Open(dir, nil)
	defer s.Close()

	s.Add(delaystore.Task{ID: "job-1", Due: time.Now().Add(time.Minute), Payload: []byte("email")})

	// Scheduling tick: deliver everything that is due.
	s.Advance(time.Now().Add(2*time.Minute), func(t delaystore.Task) {
		fmt.Println("fired:", t.ID, string(t.Payload))
	})
	// Output:
	// fired: job-1 email
}
