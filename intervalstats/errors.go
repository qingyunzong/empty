package intervalstats

import "errors"

var (
	// ErrClosed is returned by operations on a closed Store.
	ErrClosed = errors.New("intervalstats: store is closed")
	// ErrVersionPruned is returned when querying a version that has been
	// discarded by Prune. Pruned versions are never silently misread.
	ErrVersionPruned = errors.New("intervalstats: requested version has been pruned")
	// ErrVersionFuture is returned when querying a version newer than the
	// latest acknowledged version.
	ErrVersionFuture = errors.New("intervalstats: requested version is newer than the latest version")
	// ErrKeyTooLarge is returned for keys longer than 65535 bytes.
	ErrKeyTooLarge = errors.New("intervalstats: key exceeds 65535 bytes")
	// ErrInvalidPrune is returned when pruning beyond the latest version.
	ErrInvalidPrune = errors.New("intervalstats: prune version exceeds latest version")
	// ErrCorrupt is returned when on-disk state fails integrity checks.
	ErrCorrupt = errors.New("intervalstats: on-disk state is corrupt")
)
