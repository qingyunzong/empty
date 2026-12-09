package engine

import (
	"encoding/binary"
	"errors"
	"fmt"
	"sync"

	"prescreen.local/ps-4f67a2d7ad/wal"
)

// Write is the example opaque write payload carried by a commit request.
// Applications may use any payload encoding; the engine treats Payload as
// opaque bytes.
type Write struct {
	Key   string
	Value []byte
}

// Encode serializes a Write as u32 key length, key, u32 value length, value.
func (w Write) Encode() []byte {
	buf := make([]byte, 0, 8+len(w.Key)+len(w.Value))
	var lenBuf [4]byte
	binary.LittleEndian.PutUint32(lenBuf[:], uint32(len(w.Key)))
	buf = append(buf, lenBuf[:]...)
	buf = append(buf, w.Key...)
	binary.LittleEndian.PutUint32(lenBuf[:], uint32(len(w.Value)))
	buf = append(buf, lenBuf[:]...)
	buf = append(buf, w.Value...)
	return buf
}

// DecodeWrite parses a Write encoded by Encode.
func DecodeWrite(b []byte) (Write, error) {
	if len(b) < 8 {
		return Write{}, errors.New("engine: write payload too short")
	}
	keyLen := int(binary.LittleEndian.Uint32(b[0:4]))
	if 4+keyLen+4 > len(b) {
		return Write{}, errors.New("engine: write key length out of range")
	}
	key := string(b[4 : 4+keyLen])
	valOff := 4 + keyLen
	valLen := int(binary.LittleEndian.Uint32(b[valOff : valOff+4]))
	if valOff+4+valLen != len(b) {
		return Write{}, fmt.Errorf("engine: write value length out of range")
	}
	value := append([]byte(nil), b[valOff+4:valOff+4+valLen]...)
	return Write{Key: key, Value: value}, nil
}

// KV is a deterministic in-memory key/value materialized view of the commit
// log. It is safe for concurrent use and records how many times each request
// ID was applied on the live commit path versus replay.
type KV struct {
	mu         sync.RWMutex
	values     map[string][]byte
	applyCount map[string]int
}

// NewKV creates an empty KV.
func NewKV() *KV {
	return &KV{
		values:     make(map[string][]byte),
		applyCount: make(map[string]int),
	}
}

// Apply implements Materializer by decoding rec.Payload as a Write and
// upserting Key. Each call increments the per-request-ID apply counter.
func (k *KV) Apply(rec wal.Record) error {
	w, err := DecodeWrite(rec.Payload)
	if err != nil {
		return err
	}
	k.mu.Lock()
	k.values[w.Key] = append([]byte(nil), w.Value...)
	k.applyCount[rec.ID]++
	k.mu.Unlock()
	return nil
}

// Get returns the value for key.
func (k *KV) Get(key string) ([]byte, bool) {
	k.mu.RLock()
	defer k.mu.RUnlock()
	v, ok := k.values[key]
	return append([]byte(nil), v...), ok
}

// ApplyCount returns the number of Apply calls observed for requestID.
func (k *KV) ApplyCount(requestID string) int {
	k.mu.RLock()
	defer k.mu.RUnlock()
	return k.applyCount[requestID]
}

// Len returns the number of materialized keys.
func (k *KV) Len() int {
	k.mu.RLock()
	defer k.mu.RUnlock()
	return len(k.values)
}

// Snapshot returns a copy of the key/value map.
func (k *KV) Snapshot() map[string][]byte {
	k.mu.RLock()
	defer k.mu.RUnlock()
	out := make(map[string][]byte, len(k.values))
	for key, val := range k.values {
		out[key] = append([]byte(nil), val...)
	}
	return out
}
