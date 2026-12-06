package logstream

import (
	"encoding/binary"
	"hash/fnv"
	"sort"
)

// Labels is the static label set that identifies one independent log stream.
type Labels map[string]string

// FingerprintLabels returns a deterministic 64-bit FNV-1a fingerprint for the
// canonical, length-prefixed encoding of the label set. Sorting keys makes the
// result independent of map iteration and insertion order.
func FingerprintLabels(labels map[string]string) uint64 {
	keys := make([]string, 0, len(labels))
	for key := range labels {
		keys = append(keys, key)
	}
	sort.Strings(keys)

	hash := fnv.New64a()
	var length [binary.MaxVarintLen64]byte
	for _, key := range keys {
		n := binary.PutUvarint(length[:], uint64(len(key)))
		_, _ = hash.Write(length[:n])
		_, _ = hash.Write([]byte(key))

		value := labels[key]
		n = binary.PutUvarint(length[:], uint64(len(value)))
		_, _ = hash.Write(length[:n])
		_, _ = hash.Write([]byte(value))
	}
	return hash.Sum64()
}

// Fingerprint is the deterministic stream fingerprint.
func (labels Labels) Fingerprint() uint64 {
	return FingerprintLabels(labels)
}

func cloneLabels(labels map[string]string) Labels {
	cloned := make(Labels, len(labels))
	for key, value := range labels {
		cloned[key] = value
	}
	return cloned
}
