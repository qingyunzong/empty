package compilecache

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"sort"
	"sync"
)

// Cache is a crash-safe, concurrency-safe persistent directory of compiled
// artifact indexes and their dependency edges.
//
// A Cache is safe for concurrent use. Reads use an RWMutex; mutations are
// serialized through the same state lock and append one checksummed WAL frame
// before the in-memory transition becomes visible.
type Cache struct {
	dir      string
	options  options
	lockFile *os.File

	mu          sync.RWMutex
	closed      bool
	entries     map[Key]Entry
	dependents  map[Key]map[Key]struct{}
	dead        map[Key]struct{}
	sequence    uint64
	wal         *walFile
	recovery    RecoveryReport
	frameBuffer []byte
	dedupeSet   map[Key]struct{}
}

// Open opens or creates a cache directory. Recovery replays the valid prefix
// of the WAL and discards a torn/checksum-invalid tail instead of failing.
func Open(dir string, optionList ...Option) (*Cache, error) {
	config := defaultOptions()
	for _, option := range optionList {
		option(&config)
	}
	if config.snapshotBytes < 0 {
		config.snapshotBytes = defaultSnapshot
	}

	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, fmt.Errorf("compilecache: create directory %q: %w", dir, err)
	}

	lockFile, err := os.OpenFile(lockPath(dir), os.O_RDWR|os.O_CREATE, 0o600)
	if err != nil {
		return nil, fmt.Errorf("compilecache: open lock: %w", err)
	}
	if err := acquireDirectoryLock(lockFile); err != nil {
		_ = lockFile.Close()
		return nil, fmt.Errorf("compilecache: lock directory %q: %w", dir, err)
	}

	snapshot, fellBack, err := loadLatestSnapshot(dir)
	if err != nil {
		_ = releaseDirectoryLock(lockFile)
		_ = lockFile.Close()
		return nil, err
	}

	cache := &Cache{
		dir:        dir,
		options:    config,
		lockFile:   lockFile,
		entries:    make(map[Key]Entry, config.initialCapacity),
		dependents: make(map[Key]map[Key]struct{}, dependencyMapHint(config.initialCapacity)),
		dead:       make(map[Key]struct{}),
		dedupeSet:  make(map[Key]struct{}),
	}

	if snapshot != nil {
		cache.sequence = snapshot.sequence
		for index := range snapshot.entries {
			entry := snapshot.entries[index]
			cache.indexEntryLocked(entry)
		}
		for _, key := range snapshot.deadKeys {
			cache.dead[key] = struct{}{}
		}
	}

	_, walStatError := os.Stat(walPath(dir))
	cache.wal, err = openWAL(walPath(dir), config.durability == DurabilityFSync)
	if err != nil {
		_ = releaseDirectoryLock(lockFile)
		_ = lockFile.Close()
		return nil, err
	}
	if os.IsNotExist(walStatError) {
		_ = syncDirectory(dir)
	}

	report, err := cache.recoverWAL(cache.sequence)
	if err != nil {
		_ = cache.wal.close()
		_ = releaseDirectoryLock(lockFile)
		_ = lockFile.Close()
		return nil, err
	}
	report.FellBackToPreviousSnapshot = fellBack
	cache.recovery = report

	_ = os.Remove(temporarySnapshotPath(dir))
	return cache, nil
}

// Dir returns the managed directory.
func (c *Cache) Dir() string { return c.dir }

func dependencyMapHint(entryCapacity int) int {
	if entryCapacity <= 0 {
		return 0
	}
	hint := entryCapacity / 16
	if hint < 16 {
		return 16
	}
	return hint
}

// RecoveryReport returns statistics from the most recent Open recovery.
func (c *Cache) RecoveryReport() RecoveryReport { return c.recovery }

// Put stores or replaces a source-hash index record. Dependencies are direct
// header/source keys and become reverse cascade edges.
func (c *Cache) Put(key Key, index []byte, dependencies ...Key) error {
	return c.PutEntry(Entry{
		Key:          key,
		Index:        Index{Data: index},
		Dependencies: dependencies,
	})
}

// PutArtifact stores an index record pointing at a compiled artifact.
func (c *Cache) PutArtifact(key Key, artifact Artifact, dependencies ...Key) error {
	return c.PutEntry(Entry{
		Key: key,
		Index: Index{
			Artifact: artifact.Path,
			Digest:   artifact.Digest,
			Size:     artifact.Size,
		},
		Dependencies: dependencies,
	})
}

// PutEntry validates, durably appends, and atomically applies one entry and
// all of its dependency edges.
func (c *Cache) PutEntry(entry Entry) error {
	if err := validateEntryShape(entry); err != nil {
		return err
	}

	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closed {
		return ErrClosed
	}
	stored, err := c.prepareEntryLocked(entry)
	if err != nil {
		return err
	}

	sequence := c.sequence + 1
	if err := c.appendPutFrameLocked(sequence, &stored); err != nil {
		return fmt.Errorf("compilecache: append put for %q: %w", stored.Key, err)
	}

	c.sequence = sequence
	c.applyStoredEntryLocked(stored)
	c.maybeCheckpointLocked()
	return nil
}

// GetEntry returns a defensive copy of the entry for key.
func (c *Cache) GetEntry(key Key) (Entry, bool) {
	c.mu.RLock()
	defer c.mu.RUnlock()
	entry, ok := c.entries[key]
	if !ok {
		return Entry{}, false
	}
	return cloneEntry(entry), true
}

// Get returns the serialized index payload for key.
func (c *Cache) Get(key Key) ([]byte, bool) {
	entry, ok := c.GetEntry(key)
	if !ok {
		return nil, false
	}
	return entry.Index.Data, true
}

// Has reports whether a valid entry exists.
func (c *Cache) Has(key Key) bool {
	c.mu.RLock()
	defer c.mu.RUnlock()
	_, ok := c.entries[key]
	return ok
}

// IsInvalidated reports whether a key has a committed invalidation tombstone.
func (c *Cache) IsInvalidated(key Key) bool {
	c.mu.RLock()
	defer c.mu.RUnlock()
	_, ok := c.dead[key]
	return ok
}

// Invalidate cascades invalidation from a changed header/dependency key through
// the reverse dependency graph. It returns the number of removed entries.
func (c *Cache) Invalidate(root Key) (int, error) {
	report, err := c.InvalidateCascadeDetailed(root)
	if err != nil {
		return 0, err
	}
	return len(report.RemovedEntries), nil
}

// InvalidateCascade is the explicit cascade entry point.
func (c *Cache) InvalidateCascade(root Key) (int, error) {
	return c.Invalidate(root)
}

// InvalidateCascadeDetailed persists and applies a cascade and returns the
// exact removed entry keys and all traversed invalidated keys.
func (c *Cache) InvalidateCascadeDetailed(root Key) (CascadeReport, error) {
	if !root.Valid() {
		return CascadeReport{}, fmt.Errorf("%w: cascade root", ErrInvalidKey)
	}

	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closed {
		return CascadeReport{}, ErrClosed
	}

	sequence := c.sequence + 1
	payload := encodeRootPayload(root)
	if err := c.wal.append(kindInvalidate, sequence, payload); err != nil {
		return CascadeReport{}, fmt.Errorf("compilecache: append invalidation for %q: %w", root, err)
	}

	c.sequence = sequence
	report := c.invalidateLocked(root)
	c.maybeCheckpointLocked()
	return report, nil
}

// Delete removes one entry and its outgoing edges without traversing
// downstream dependents.
func (c *Cache) Delete(key Key) error {
	if !key.Valid() {
		return fmt.Errorf("%w: delete key", ErrInvalidKey)
	}

	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closed {
		return ErrClosed
	}

	sequence := c.sequence + 1
	payload := encodeRootPayload(key)
	if err := c.wal.append(kindDelete, sequence, payload); err != nil {
		return fmt.Errorf("compilecache: append delete for %q: %w", key, err)
	}

	c.sequence = sequence
	c.deleteLocked(key)
	c.maybeCheckpointLocked()
	return nil
}

// Checkpoint writes a consistent snapshot, atomically publishes it, and
// truncates the replayed WAL prefix.
func (c *Cache) Checkpoint() error {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closed {
		return ErrClosed
	}
	return c.checkpointLocked()
}

// Stats returns a consistent summary.
func (c *Cache) Stats() Stats {
	c.mu.RLock()
	defer c.mu.RUnlock()
	edges := 0
	for _, dependents := range c.dependents {
		edges += len(dependents)
	}
	return Stats{
		Entries:         len(c.entries),
		DependencyEdges: edges,
		InvalidatedKeys: len(c.dead),
		Sequence:        c.sequence,
		WALBytes:        c.wal.bytes,
		Recovery:        c.recovery,
	}
}

// Validate checks entry/edge/tombstone invariants. It is intended for tests
// and diagnostics.
func (c *Cache) Validate() error {
	c.mu.RLock()
	defer c.mu.RUnlock()

	for key, entry := range c.entries {
		if entry.Key != key {
			return fmt.Errorf("compilecache: map key %q does not match entry key %q", key, entry.Key)
		}
		for _, dependency := range entry.Dependencies {
			if !dependency.Valid() {
				return fmt.Errorf("compilecache: entry %q has invalid dependency", key)
			}
			if _, invalid := c.dead[dependency]; invalid {
				return fmt.Errorf("compilecache: entry %q depends on invalidated key %q", key, dependency)
			}
			dependents, ok := c.dependents[dependency]
			if !ok {
				return fmt.Errorf("compilecache: missing reverse edge for %q -> %q", key, dependency)
			}
			if _, ok := dependents[key]; !ok {
				return fmt.Errorf("compilecache: reverse edge lacks %q for %q", key, dependency)
			}
		}
	}

	for dependency, sources := range c.dependents {
		for source := range sources {
			entry, ok := c.entries[source]
			if !ok {
				return fmt.Errorf("compilecache: stale reverse edge %q -> %q", source, dependency)
			}
			found := false
			for _, current := range entry.Dependencies {
				if current == dependency {
					found = true
					break
				}
			}
			if !found {
				return fmt.Errorf("compilecache: reverse edge %q -> %q is not in entry", source, dependency)
			}
		}
	}
	return nil
}

// Close flushes? The WAL writer has no userspace buffering. It closes files
// and releases the directory lock.
func (c *Cache) Close() error {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closed {
		return nil
	}
	c.closed = true

	walErr := c.wal.close()
	lockErr := releaseDirectoryLock(c.lockFile)
	fileErr := c.lockFile.Close()
	if walErr != nil {
		return walErr
	}
	if lockErr != nil {
		return lockErr
	}
	return fileErr
}

func (c *Cache) ensureDependenciesAliveLocked(dependencies []Key) error {
	for _, dependency := range dependencies {
		if _, invalid := c.dead[dependency]; invalid {
			return fmt.Errorf("%w: %q", ErrDependencyInvalidated, dependency)
		}
	}
	return nil
}

func validateEntryShape(entry Entry) error {
	if !entry.Key.Valid() {
		return fmt.Errorf("%w: %q", ErrInvalidKey, entry.Key)
	}
	if len(entry.Index.Artifact) > maxStringLen || len(entry.Index.Digest) > maxKeyLen {
		return fmt.Errorf("%w: artifact metadata too large", ErrInvalidEntry)
	}
	if entry.Index.Size < 0 || len(entry.Index.Data) > maxPayloadLen {
		return fmt.Errorf("%w: invalid index metadata or payload", ErrInvalidEntry)
	}
	if len(entry.Dependencies) > 1_000_000 {
		return fmt.Errorf("%w: too many dependencies", ErrInvalidEntry)
	}
	for _, dependency := range entry.Dependencies {
		if !dependency.Valid() {
			return fmt.Errorf("%w: empty or oversized dependency", ErrInvalidKey)
		}
	}
	return nil
}

func (c *Cache) prepareEntryLocked(entry Entry) (Entry, error) {
	dependencies := make([]Key, 0, len(entry.Dependencies))
	if len(entry.Dependencies) > 32 {
		for _, dependency := range entry.Dependencies {
			if _, duplicate := c.dedupeSet[dependency]; duplicate {
				continue
			}
			c.dedupeSet[dependency] = struct{}{}
			dependencies = append(dependencies, dependency)
		}
		clear(c.dedupeSet)
	} else {
		for _, dependency := range entry.Dependencies {
			if dependencyExists(dependencies, dependency) {
				continue
			}
			dependencies = append(dependencies, dependency)
		}
	}

	if err := c.ensureDependenciesAliveLocked(dependencies); err != nil {
		return Entry{}, err
	}

	stored := Entry{
		Key: entry.Key,
		Index: Index{
			Artifact: entry.Index.Artifact,
			Digest:   entry.Index.Digest,
			Size:     entry.Index.Size,
		},
		Dependencies: dependencies,
	}
	if entry.Index.Data != nil {
		stored.Index.Data = cloneBytes(entry.Index.Data)
	}
	return stored, nil
}

func (c *Cache) appendPutFrameLocked(sequence uint64, entry *Entry) error {
	frame := c.frameBuffer[:0]
	frame = append(frame, walMagic...)
	frame = append(frame, walVersion, kindPut, 0, 0)
	frame = binary.BigEndian.AppendUint64(frame, sequence)
	lengthOffset := len(frame)
	frame = binary.BigEndian.AppendUint32(frame, 0)
	payloadStart := len(frame)
	frame = appendEntryPayload(frame, entry)
	binary.BigEndian.PutUint32(frame[lengthOffset:], uint32(len(frame)-payloadStart))
	checksum := crc32.ChecksumIEEE(frame)
	frame = binary.BigEndian.AppendUint32(frame, checksum)
	c.frameBuffer = frame
	return c.wal.writeFrame(frame)
}

func (c *Cache) indexEntryLocked(entry Entry) {
	c.entries[entry.Key] = entry
	c.addEdgesLocked(&entry)
}

func (c *Cache) applyStoredEntryLocked(entry Entry) {
	if previous, ok := c.entries[entry.Key]; ok {
		if equalKeySlices(previous.Dependencies, entry.Dependencies) {
			c.entries[entry.Key] = entry
			delete(c.dead, entry.Key)
			return
		}
		previousCopy := previous
		c.removeEdgesLocked(&previousCopy)
	}
	c.entries[entry.Key] = entry
	c.addEdgesLocked(&entry)
	delete(c.dead, entry.Key)
}

func dependencyExists(dependencies []Key, candidate Key) bool {
	for _, dependency := range dependencies {
		if dependency == candidate {
			return true
		}
	}
	return false
}

func equalKeySlices(left, right []Key) bool {
	if len(left) != len(right) {
		return false
	}
	for index := range left {
		if left[index] != right[index] {
			return false
		}
	}
	return true
}

func (c *Cache) applyPutLocked(entry Entry) {
	c.applyStoredEntryLocked(entry)
}

func (c *Cache) addEdgesLocked(entry *Entry) {
	for _, dependency := range entry.Dependencies {
		sources, ok := c.dependents[dependency]
		if !ok {
			sources = make(map[Key]struct{})
			c.dependents[dependency] = sources
		}
		sources[entry.Key] = struct{}{}
	}
}

func (c *Cache) removeEdgesLocked(entry *Entry) {
	for _, dependency := range entry.Dependencies {
		sources, ok := c.dependents[dependency]
		if !ok {
			continue
		}
		delete(sources, entry.Key)
		if len(sources) == 0 {
			delete(c.dependents, dependency)
		}
	}
}

func (c *Cache) deleteLocked(key Key) {
	if entry, ok := c.entries[key]; ok {
		entryCopy := entry
		c.removeEdgesLocked(&entryCopy)
		delete(c.entries, key)
	}
}

func (c *Cache) invalidateLocked(root Key) CascadeReport {
	invalidated := make(map[Key]struct{})
	invalidated[root] = struct{}{}
	queue := []Key{root}

	for len(queue) > 0 {
		node := queue[0]
		queue = queue[1:]
		for source := range c.dependents[node] {
			if _, seen := invalidated[source]; seen {
				continue
			}
			invalidated[source] = struct{}{}
			queue = append(queue, source)
		}
	}

	keys := make([]Key, 0, len(invalidated))
	for key := range invalidated {
		keys = append(keys, key)
	}
	sort.Slice(keys, func(i, j int) bool { return keys[i] < keys[j] })

	removed := make([]Key, 0)
	for _, key := range keys {
		if entry, ok := c.entries[key]; ok {
			entryCopy := entry
			c.removeEdgesLocked(&entryCopy)
			delete(c.entries, key)
			removed = append(removed, key)
		}
		c.dead[key] = struct{}{}
	}
	sort.Slice(removed, func(i, j int) bool { return removed[i] < removed[j] })

	return CascadeReport{Root: root, RemovedEntries: removed, InvalidatedKeys: keys}
}

func (c *Cache) checkpointLocked() error {
	entries := make([]Entry, 0, len(c.entries))
	for _, entry := range c.entries {
		entries = append(entries, cloneEntry(entry))
	}
	sort.Slice(entries, func(i, j int) bool { return entries[i].Key < entries[j].Key })

	deadKeys := make([]Key, 0, len(c.dead))
	for key := range c.dead {
		deadKeys = append(deadKeys, key)
	}
	sort.Slice(deadKeys, func(i, j int) bool { return deadKeys[i] < deadKeys[j] })

	data := encodeSnapshot(c.sequence, entries, deadKeys)
	if err := publishSnapshot(c.dir, data); err != nil {
		return fmt.Errorf("compilecache: publish snapshot: %w", err)
	}
	if err := c.wal.truncate(0); err != nil {
		return fmt.Errorf("compilecache: truncate WAL after snapshot: %w", err)
	}
	if err := c.wal.sync(); err != nil {
		return fmt.Errorf("compilecache: sync truncated WAL: %w", err)
	}
	return nil
}

func (c *Cache) maybeCheckpointLocked() {
	if c.options.snapshotBytes <= 0 || c.wal.bytes < c.options.snapshotBytes {
		return
	}
	if err := c.checkpointLocked(); err != nil {
		c.options.logger("compilecache: automatic checkpoint failed: %v", err)
	}
}

func (c *Cache) recoverWAL(snapshotSequence uint64) (RecoveryReport, error) {
	reader, err := os.Open(c.wal.path)
	if err != nil {
		return RecoveryReport{}, err
	}
	defer reader.Close()

	info, err := reader.Stat()
	if err != nil {
		return RecoveryReport{}, err
	}
	fileSize := info.Size()

	report := RecoveryReport{SnapshotSequence: snapshotSequence}
	header := make([]byte, walHeaderSize)
	var offset, validOffset int64
	var lastUint64 uint64

	for {
		n, readErr := io.ReadFull(reader, header)
		offset += int64(n)
		if readErr != nil {
			if errors.Is(readErr, io.EOF) || errors.Is(readErr, io.ErrUnexpectedEOF) {
				break
			}
			return report, readErr
		}

		if string(header[0:4]) != walMagic || header[4] != walVersion {
			break
		}
		kind := header[5]
		sequence := binary.BigEndian.Uint64(header[8:16])
		payloadLength := binary.BigEndian.Uint32(header[16:20])
		if uint64(payloadLength) > maxPayloadLen {
			break
		}

		payload := make([]byte, payloadLength)
		n, readErr = io.ReadFull(reader, payload)
		offset += int64(n)
		if readErr != nil {
			break
		}

		checksumBytes := make([]byte, walCRCFullSize)
		n, readErr = io.ReadFull(reader, checksumBytes)
		offset += int64(n)
		if readErr != nil {
			break
		}

		expectedChecksum := binary.BigEndian.Uint32(checksumBytes)
		checksum := crc32.NewIEEE()
		checksum.Write(header)
		checksum.Write(payload)
		if checksum.Sum32() != expectedChecksum {
			break
		}

		validOffset = offset
		report.WALFrames++
		if sequence > lastUint64 {
			lastUint64 = sequence
		}

		if sequence <= snapshotSequence {
			continue
		}
		report.ReplayedRecords++
		if err := c.applyWALRecord(kind, sequence, payload); err != nil {
			return report, err
		}
	}

	if validOffset < fileSize {
		if err := c.wal.truncate(validOffset); err != nil {
			return report, err
		}
		if err := c.wal.sync(); err != nil {
			return report, err
		}
		report.TruncatedTailBytes = fileSize - validOffset
	}
	if lastUint64 > c.sequence {
		c.sequence = lastUint64
	}
	return report, nil
}

func (c *Cache) applyWALRecord(kind byte, sequence uint64, payload []byte) error {
	switch kind {
	case kindPut:
		entry, err := decodeEntryPayload(payload)
		if err != nil {
			return err
		}
		c.applyPutLocked(entry)
		return nil
	case kindInvalidate:
		root, err := decodeRootPayload(payload)
		if err != nil {
			return err
		}
		c.invalidateLocked(root)
		return nil
	case kindDelete:
		key, err := decodeRootPayload(payload)
		if err != nil {
			return err
		}
		c.deleteLocked(key)
		return nil
	default:
		return fmt.Errorf("%w: unknown kind %d at sequence %d", ErrWALCorrupt, kind, sequence)
	}
}
