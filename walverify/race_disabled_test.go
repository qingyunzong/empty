//go:build !race

package wal_test

func raceDetectorEnabled() bool {
	return false
}
