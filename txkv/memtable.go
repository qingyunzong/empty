package txkv

import (
	"sort"
	"sync"

	"prescreen.local/ps-bd3f929951/intervallock"
)

// KeyValue is one scanned key/value pair.
type KeyValue struct {
	Key   string
	Value []byte
}

type memTable struct {
	mu     sync.RWMutex
	values map[string][]byte
	keys   []string
}

func newMemTable() *memTable {
	return &memTable{values: make(map[string][]byte)}
}

func cloneBytes(value []byte) []byte {
	if value == nil {
		return nil
	}
	return append([]byte(nil), value...)
}

func (m *memTable) get(key string) ([]byte, bool) {
	m.mu.RLock()
	defer m.mu.RUnlock()
	value, ok := m.values[key]
	return cloneBytes(value), ok
}

func (m *memTable) put(key string, value []byte) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if _, exists := m.values[key]; !exists {
		pos := sort.SearchStrings(m.keys, key)
		m.keys = append(m.keys, "")
		copy(m.keys[pos+1:], m.keys[pos:])
		m.keys[pos] = key
	}
	m.values[key] = cloneBytes(value)
}

func (m *memTable) delete(key string) bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	if _, exists := m.values[key]; !exists {
		return false
	}
	delete(m.values, key)
	pos := sort.SearchStrings(m.keys, key)
	if pos < len(m.keys) && m.keys[pos] == key {
		m.keys = append(m.keys[:pos], m.keys[pos+1:]...)
	}
	return true
}

func (m *memTable) scan(r intervallock.Range) []KeyValue {
	m.mu.RLock()
	defer m.mu.RUnlock()
	rows := make([]KeyValue, 0)
	for _, key := range m.keys {
		if r.ContainsKey(key) {
			rows = append(rows, KeyValue{Key: key, Value: cloneBytes(m.values[key])})
		}
	}
	return rows
}

func (m *memTable) snapshot() map[string][]byte {
	m.mu.RLock()
	defer m.mu.RUnlock()
	result := make(map[string][]byte, len(m.values))
	for key, value := range m.values {
		result[key] = cloneBytes(value)
	}
	return result
}
