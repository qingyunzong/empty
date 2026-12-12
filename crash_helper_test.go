package taskstate

import (
	"fmt"
	"os"
	"os/exec"
	"testing"
	"time"
)

func TestTaskStoreCrashHelper(t *testing.T) {
	path := os.Getenv("TASKSTATE_CRASH_HELPER")
	if path == "" {
		t.Skip("subprocess helper")
	}
	st, err := Open(path)
	if err != nil {
		fmt.Fprintf(os.Stderr, "open: %v\n", err)
		os.Exit(2)
	}
	if err := st.Create("crash-task", []byte("input")); err != nil {
		fmt.Fprintf(os.Stderr, "create: %v\n", err)
		os.Exit(2)
	}
	lease, err := st.Claim("crasher", time.Hour)
	if err != nil {
		fmt.Fprintf(os.Stderr, "claim: %v\n", err)
		os.Exit(2)
	}
	if err := st.Commit(lease, []byte("durable")); err != nil {
		fmt.Fprintf(os.Stderr, "commit: %v\n", err)
		os.Exit(2)
	}
	fmt.Println("ACK")
	os.Exit(0)
}

func helperCommand(t *testing.T, path string) *exec.Cmd {
	t.Helper()
	cmd := exec.Command(os.Args[0], "-test.run=^TestTaskStoreCrashHelper$")
	cmd.Env = append(os.Environ(), "TASKSTATE_CRASH_HELPER="+path)
	return cmd
}
