package swiftring

import (
	"fmt"
	"math"
	"sort"
	"time"
)

// Builder constructs and incrementally rebalances a Swift-style ring. It is not
// safe for concurrent use; publish the immutable Ring snapshots returned by
// Rebalance to concurrent readers.
type Builder struct {
	partPower      int
	partitionCount int
	replicaCount   float64
	baseReplicas   int
	rowCount       int
	extraFraction  float64
	extraParts     map[int]bool

	minPartHours time.Duration
	clock        Clock

	devices   map[int]*Device
	deviceSeq int

	ring  *Ring
	round int

	lastMove map[int]time.Time
	events   []MoveEvent

	maxRefinePasses int
}

// BuilderOption configures a Builder at construction.
type BuilderOption func(*Builder)

// WithClock injects the time source used for cooldown timestamps.
func WithClock(clock Clock) BuilderOption {
	return func(b *Builder) {
		if clock != nil {
			b.clock = clock
		}
	}
}

// WithMaxRefinePasses bounds the local-search passes per rebalance.
func WithMaxRefinePasses(passes int) BuilderOption {
	return func(b *Builder) {
		if passes > 0 {
			b.maxRefinePasses = passes
		}
	}
}

// NewBuilder creates a ring builder. partPower yields 2^partPower partitions;
// replicaCount may be an integer (3) or fractional (2.5); minPartHours is the
// per-partition migration cooldown.
func NewBuilder(partPower int, replicaCount float64, minPartHours time.Duration, opts ...BuilderOption) (*Builder, error) {
	if partPower < 0 || partPower > 30 {
		return nil, fmt.Errorf("%w: partPower must be in [0,30], got %d", ErrInvalidConfig, partPower)
	}
	if math.IsNaN(replicaCount) || math.IsInf(replicaCount, 0) || replicaCount < 1 {
		return nil, fmt.Errorf("%w: replicaCount must be finite and >= 1, got %v", ErrInvalidConfig, replicaCount)
	}
	if minPartHours < 0 {
		return nil, fmt.Errorf("%w: minPartHours must be >= 0, got %s", ErrInvalidConfig, minPartHours)
	}

	partitionCount := 1 << partPower
	base := int(math.Floor(replicaCount + 1e-12))
	fraction := replicaCount - float64(base)
	if fraction < 0 {
		fraction = 0
	}
	rowCount := base
	if fraction > 1e-9 {
		rowCount++
	}

	b := &Builder{
		partPower:       partPower,
		partitionCount:  partitionCount,
		replicaCount:    replicaCount,
		baseReplicas:    base,
		rowCount:        rowCount,
		extraFraction:   fraction,
		extraParts:      extraPartSet(partitionCount, fraction),
		minPartHours:    minPartHours,
		clock:           func() time.Time { return time.Now() },
		devices:         make(map[int]*Device),
		lastMove:        make(map[int]time.Time),
		maxRefinePasses: defaultRefinePasses,
	}
	for _, opt := range opts {
		opt(b)
	}
	return b, nil
}

// PartPower returns the configured exponent.
func (b *Builder) PartPower() int { return b.partPower }

// PartitionCount returns 2^partPower.
func (b *Builder) PartitionCount() int { return b.partitionCount }

// ReplicaCount returns the configured replica count.
func (b *Builder) ReplicaCount() float64 { return b.replicaCount }

// MinPartHours returns the cooldown duration.
func (b *Builder) MinPartHours() time.Duration { return b.minPartHours }

// AddDevice registers a device with a generated stable id and returns it.
// Weight must be non-negative; weight zero registers the device as draining.
func (b *Builder) AddDevice(region, zone, server, device string, weight float64) *Device {
	b.deviceSeq++
	d := &Device{
		ID:       b.deviceSeq,
		Name:     fmt.Sprintf("%s/%s/%s/%s", region, zone, server, device),
		Topology: Topology{Region: region, Zone: zone, Server: server, Device: device},
		Weight:   weight,
	}
	if weight > 0 {
		d.State = DeviceActive
	} else {
		d.State = DeviceDraining
	}
	b.devices[d.ID] = d
	return d
}

// AddDeviceWithID registers a device with an explicit id (useful when mirroring
// an external inventory).
func (b *Builder) AddDeviceWithID(id int, region, zone, server, device string, weight float64) (*Device, error) {
	if _, exists := b.devices[id]; exists {
		return nil, fmt.Errorf("%w: id=%d", ErrDeviceExists, id)
	}
	d := &Device{
		ID:       id,
		Name:     fmt.Sprintf("%s/%s/%s/%s", region, zone, server, device),
		Topology: Topology{Region: region, Zone: zone, Server: server, Device: device},
		Weight:   weight,
	}
	if weight > 0 {
		d.State = DeviceActive
	} else {
		d.State = DeviceDraining
	}
	b.devices[id] = d
	if id > b.deviceSeq {
		b.deviceSeq = id
	}
	return d, nil
}

// RemoveDevice completely removes a device from the cluster. Its partitions
// are force-migrated on the next Rebalance regardless of cooldown.
func (b *Builder) RemoveDevice(id int) error {
	d, ok := b.devices[id]
	if !ok {
		return fmt.Errorf("%w: id=%d", ErrDeviceNotFound, id)
	}
	d.State = DeviceRemoved
	d.Weight = 0
	return nil
}

// SetWeight updates a device weight. A non-positive weight drains the device
// (it keeps existing replicas until cooldown-gated rebalance moves them); a
// positive weight reactivates a draining device.
func (b *Builder) SetWeight(id int, weight float64) error {
	d, ok := b.devices[id]
	if !ok {
		return fmt.Errorf("%w: id=%d", ErrDeviceNotFound, id)
	}
	if d.State == DeviceRemoved {
		return fmt.Errorf("%w: id=%d", ErrRemovedDevice, id)
	}
	if math.IsNaN(weight) || math.IsInf(weight, 0) || weight < 0 {
		return fmt.Errorf("swiftring: invalid weight %v for device %d", weight, id)
	}
	d.Weight = weight
	if weight > 0 {
		d.State = DeviceActive
	} else {
		d.State = DeviceDraining
	}
	return nil
}

// Device returns a value snapshot of the device with the given id.
func (b *Builder) Device(id int) (Device, bool) {
	d, ok := b.devices[id]
	if !ok {
		return Device{}, false
	}
	return *d, true
}

// Devices returns value snapshots of all registered devices sorted by id.
func (b *Builder) Devices() []Device {
	ids := make([]int, 0, len(b.devices))
	for id := range b.devices {
		ids = append(ids, id)
	}
	sort.Ints(ids)
	out := make([]Device, 0, len(ids))
	for _, id := range ids {
		out = append(out, *b.devices[id])
	}
	return out
}

// Ring returns the latest published ring snapshot, or nil before the first
// Rebalance.
func (b *Builder) Ring() *Ring { return b.ring }

// MoveLog returns a copy of the full append-only migration event log.
func (b *Builder) MoveLog() []MoveEvent {
	out := make([]MoveEvent, len(b.events))
	copy(out, b.events)
	return out
}

// LastMoveAt returns the last migration timestamp recorded for a partition.
func (b *Builder) LastMoveAt(partition int) (time.Time, bool) {
	t, ok := b.lastMove[partition]
	return t, ok
}

// RebalanceReport summarizes one Rebalance call.
type RebalanceReport struct {
	Round              int
	At                 time.Time
	Initial            bool
	PartitionCount     int
	EligiblePartitions int
	LockedPartitions   int
	ForcedPartitions   int
	MovedPartitions    int
	MigrationSlots     int
	Events             []MoveEvent
	OverloadBefore     float64
	OverloadAfter      float64
	ConflictRateAfter  float64
	BalanceAfter       BalanceReport
	DispersionAfter    DispersionReport
}

// Rebalance builds the initial ring on first call or performs one cooldown
// gated incremental rebalance afterwards. Each call migrates a partition at
// most once and only touches partitions whose cooldown has elapsed or whose
// current assignment references a completely removed device.
func (b *Builder) Rebalance() (*Ring, *RebalanceReport, error) {
	now := b.clock()
	b.round++
	report := &RebalanceReport{
		Round:          b.round,
		At:             now,
		PartitionCount: b.partitionCount,
	}

	placeable := b.placeableDevices()
	if len(placeable) == 0 {
		b.round--
		return nil, nil, fmt.Errorf("%w: add at least one device with positive weight", ErrNoPlaceable)
	}

	if b.ring == nil {
		return b.buildInitial(now, placeable, report)
	}
	return b.rebalanceIncremental(now, placeable, report)
}

func (b *Builder) buildInitial(now time.Time, placeable []*Device, report *RebalanceReport) (*Ring, *RebalanceReport, error) {
	assign, err := b.greedyPlacement(b.partitionCount, b.rowCount, b.baseReplicas, b.extraParts, placeable)
	if err != nil {
		b.round--
		return nil, nil, err
	}
	baseline := cloneAssign(assign)
	allMovable := make([]bool, b.partitionCount)
	for p := range allMovable {
		allMovable[p] = true
	}
	if err := b.refine(assign, baseline, allMovable, placeable); err != nil {
		b.round--
		return nil, nil, err
	}
	ring := b.publish(assign, now)
	b.ring = ring
	report.Initial = true
	b.fillStats(report, ring)
	return ring, report, nil
}

func (b *Builder) rebalanceIncremental(now time.Time, placeable []*Device, report *RebalanceReport) (*Ring, *RebalanceReport, error) {
	report.OverloadBefore = b.ring.OverloadRate()

	oldMatrix := b.ring.Replica2Part2DevID()
	current := make([][]int, b.partitionCount)
	for p := 0; p < b.partitionCount; p++ {
		slots := make([]int, b.rowCount)
		for row := 0; row < b.rowCount; row++ {
			slots[row] = oldMatrix[row][p]
		}
		current[p] = slots
	}

	movable := make([]bool, b.partitionCount)
	forced := make([]bool, b.partitionCount)
	for p := 0; p < b.partitionCount; p++ {
		referencesRemoved := false
		for _, id := range current[p] {
			if id < 0 {
				continue
			}
			device, ok := b.devices[id]
			if !ok || device.State == DeviceRemoved {
				referencesRemoved = true
				break
			}
		}
		_, _, cooled := b.CooldownStatus(p, now)
		move := cooled || referencesRemoved
		movable[p] = move
		forced[p] = referencesRemoved
		if move {
			report.EligiblePartitions++
		} else {
			report.LockedPartitions++
		}
		if referencesRemoved {
			report.ForcedPartitions++
		}
	}

	assign := cloneAssign(current)
	if err := b.refine(assign, current, movable, placeable); err != nil {
		return nil, nil, err
	}

	// Escape local-search optima: also build a quota/topology greedy
	// reconstruction and polish it. The full reconstruction is only allowed
	// when every partition is movable, so cooldown-frozen partitions are
	// never touched. Keep whichever candidate minimizes the full objective
	// (topology + balance + migration).
	targets := weightTargets(current, placeable)
	costLocal := objectiveCost(b, assign, current, targets)
	allMovable := true
	for _, move := range movable {
		if !move {
			allMovable = false
			break
		}
	}
	if allMovable && assignMaxOverload(assign, placeable) > escapeOverloadThreshold {
		rebuilt, greedyErr := b.greedyPlacement(b.partitionCount, b.rowCount,
			b.baseReplicas, b.extraParts, placeable)
		if greedyErr == nil {
			if err := b.refine(rebuilt, current, movable, placeable); err == nil {
				costRebuilt := objectiveCost(b, rebuilt, current, targets)
				if costRebuilt < costLocal {
					assign = rebuilt
				}
			}
		}
	}

	events := make([]MoveEvent, 0)
	for p := 0; p < b.partitionCount; p++ {
		moves := make([]SlotMove, 0)
		for row := 0; row < b.rowCount; row++ {
			if assign[p][row] != current[p][row] {
				moves = append(moves, SlotMove{
					Replica: row,
					From:    current[p][row],
					To:      assign[p][row],
				})
			}
		}
		if len(moves) == 0 {
			continue
		}
		report.MovedPartitions++
		report.MigrationSlots += len(moves)
		b.lastMove[p] = now
		event := MoveEvent{
			Round:     b.round,
			Partition: p,
			At:        now,
			Forced:    forced[p],
			Moves:     moves,
		}
		events = append(events, event)
		b.events = append(b.events, event)
	}
	report.Events = events

	ring := b.publish(assign, now)
	b.ring = ring
	b.fillStats(report, ring)
	return ring, report, nil
}

func (b *Builder) fillStats(report *RebalanceReport, ring *Ring) {
	report.OverloadAfter = ring.OverloadRate()
	dispersion := ring.DispersionReport()
	report.ConflictRateAfter = dispersion.ConflictRate
	report.BalanceAfter = ring.BalanceReport()
	report.DispersionAfter = dispersion
}

// publish builds an immutable Ring snapshot from a per-partition assignment.
func (b *Builder) publish(assign [][]int, now time.Time) *Ring {
	matrix := make([][]int, b.rowCount)
	for row := 0; row < b.rowCount; row++ {
		matrix[row] = make([]int, b.partitionCount)
		for p := 0; p < b.partitionCount; p++ {
			matrix[row][p] = assign[p][row]
		}
	}
	devices := make(map[int]Device, len(b.devices))
	ids := make([]int, 0, len(b.devices))
	for id, d := range b.devices {
		devices[id] = *d
		ids = append(ids, id)
	}
	sort.Ints(ids)
	return &Ring{
		partPower:      b.partPower,
		partitionCount: b.partitionCount,
		replicaCount:   b.replicaCount,
		baseReplicas:   b.baseReplicas,
		rowCount:       b.rowCount,
		extraParts:     b.extraParts,
		minPartHours:   b.minPartHours,
		matrix:         matrix,
		devices:        devices,
		deviceIDs:      ids,
		createdAt:      now,
		round:          b.round,
	}
}
