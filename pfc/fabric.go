package pfc

import (
	"container/heap"
	"errors"
	"fmt"
	"time"
)

// EventKind identifies a simulator event.
type EventKind uint8

const (
	// EventTx marks the start of a data packet transmission.
	EventTx EventKind = iota
	// EventDeliver marks a packet delivered to a local sink or leaving the TTL
	// horizon.
	EventDeliver
	// EventDrop marks a packet rejected by a full ingress buffer.
	EventDrop
	// EventPFCXOFF marks an XOFF/refresh PFC frame sent upstream.
	EventPFCXOFF
	// EventPFCXON marks a PauseTime=0 frame sent upstream.
	EventPFCXON
	// EventPFCRefresh marks a periodic XOFF refresh.
	EventPFCRefresh
	// EventPauseApplied marks an accepted nonzero PAUSE for a class.
	EventPauseApplied
	// EventPauseReleased marks an accepted PauseTime=0 frame.
	EventPauseReleased
	// EventPauseExpired marks expiry of a local pause timer.
	EventPauseExpired
	// EventPauseIgnored marks a PFC frame ignored during watchdog recovery.
	EventPauseIgnored
	// EventWatchdogTriggered marks entry into watchdog recovery.
	EventWatchdogTriggered
	// EventWatchdogRecovered marks the end of watchdog recovery.
	EventWatchdogRecovered
)

// String returns a stable event name.
func (k EventKind) String() string {
	switch k {
	case EventTx:
		return "tx"
	case EventDeliver:
		return "deliver"
	case EventDrop:
		return "drop"
	case EventPFCXOFF:
		return "pfc-xoff"
	case EventPFCXON:
		return "pfc-xon"
	case EventPFCRefresh:
		return "pfc-refresh"
	case EventPauseApplied:
		return "pause-applied"
	case EventPauseReleased:
		return "pause-released"
	case EventPauseExpired:
		return "pause-expired"
	case EventPauseIgnored:
		return "pause-ignored"
	case EventWatchdogTriggered:
		return "watchdog-triggered"
	case EventWatchdogRecovered:
		return "watchdog-recovered"
	default:
		return "unknown"
	}
}

// Event is one observation from the fabric simulator.
type Event struct {
	Time   time.Duration
	Kind   EventKind
	Port   int
	Class  int
	Quanta uint16
}

// FabricConfig configures a simulated lossless Ethernet fabric.
type FabricConfig struct {
	// LinkRateBitsPerSec is the line rate used for packet serialization and
	// pause-quanta conversion.
	LinkRateBitsPerSec uint64
	// LinkDelay is the one-way propagation delay for data frames.
	LinkDelay time.Duration
	// PFCDelay is the one-way propagation delay for PFC control frames. A zero
	// value inherits LinkDelay.
	PFCDelay time.Duration
	// RecordEvents enables the in-memory event log used by tests and analysis.
	RecordEvents bool
}

// PortConfig configures one switch port.
type PortConfig struct {
	ID                   int
	MAC                  MAC
	Buffers              [PFCClassCount]BufferConfig
	Watchdog             WatchdogConfig
	ETS                  ETSConfig
	EgressRateBitsPerSec uint64
}

// PortStats accumulates per-class port counters.
type PortStats struct {
	Enqueued           [PFCClassCount]uint64
	Drops              [PFCClassCount]uint64
	TxPackets          [PFCClassCount]uint64
	TxBytes            [PFCClassCount]uint64
	TxWhileOtherPaused [PFCClassCount]uint64
	Delivered          [PFCClassCount]uint64
	PFCXOFF            [PFCClassCount]uint64
	PFCXON             [PFCClassCount]uint64
	PFCRefresh         [PFCClassCount]uint64
	PauseReceived      [PFCClassCount]uint64
	PauseIgnored       [PFCClassCount]uint64
	WatchdogTriggers   [PFCClassCount]uint64
}

// TotalDrops returns the sum of dropped packets across all classes.
func (s PortStats) TotalDrops() uint64 { return sumArray(s.Drops) }

// TotalDelivered returns the sum of locally delivered packets.
func (s PortStats) TotalDelivered() uint64 { return sumArray(s.Delivered) }

// TotalTx returns the sum of transmitted packets.
func (s PortStats) TotalTx() uint64 { return sumArray(s.TxPackets) }

func sumArray(a [PFCClassCount]uint64) uint64 {
	var total uint64
	for _, v := range a {
		total += v
	}
	return total
}

// Packet is one simulated data frame.
type Packet struct {
	ID        uint64
	Class     int
	SizeBytes int
	SrcPort   int
	TTL       int
}

// Port is one simulated lossless Ethernet switch port. Each traffic class has
// an independent buffer and pause timer. A packet is admitted into the buffer,
// then selected for egress by the port's ETS scheduler.
type Port struct {
	id     int
	mac    MAC
	fabric *Fabric
	cfg    PortConfig

	buffers  [PFCClassCount]*Buffer
	receiver *PauseReceiver
	ets      *ETS
	queue    [PFCClassCount][]*Packet

	upstream   *Port
	downstream *Port

	txBusy bool
	stats  PortStats

	refreshGen [PFCClassCount]uint64
	wakeGen    uint64
}

// ID returns the configured port identifier.
func (p *Port) ID() int { return p.id }

// MAC returns the port's source MAC address.
func (p *Port) MAC() MAC { return p.mac }

// Stats returns a snapshot of the port counters.
func (p *Port) Stats() PortStats { return p.stats }

// WatchdogStats returns a snapshot of the port's PFC watchdog counters.
func (p *Port) WatchdogStats() WatchdogStats { return p.receiver.Stats() }

// Buffer returns the per-class ingress buffer.
func (p *Port) Buffer(tc int) *Buffer {
	if tc < 0 || tc >= PFCClassCount {
		return nil
	}
	return p.buffers[tc]
}

// Occupancy returns the current buffered bytes for a class.
func (p *Port) Occupancy(tc int) int {
	if tc < 0 || tc >= PFCClassCount {
		return 0
	}
	return p.buffers[tc].Occupancy()
}

// Paused reports whether the port is currently respecting a downstream PAUSE
// for a class.
func (p *Port) Paused(tc int, now time.Duration) bool {
	return p.receiver.Paused(tc, now)
}

// InWatchdogRecovery reports whether a class is inside a watchdog recovery
// window.
func (p *Port) InWatchdogRecovery(tc int, now time.Duration) bool {
	return p.receiver.InRecovery(tc, now)
}

// Fabric is a deterministic discrete-event simulator with one shared
// per-class store-and-forward queue per port. This shared-buffer model is
// sufficient to exercise PFC backpressure and ring deadlocks: a paused egress
// class stops draining its queue while the upstream neighbor continues to
// enqueue into it.
type Fabric struct {
	cfg FabricConfig

	now       time.Duration
	seq       uint64
	events    simEventHeap
	portMap   map[int]*Port
	ports     []*Port
	eventsLog []Event
	nextID    uint64
}

// NewFabric constructs an empty fabric.
func NewFabric(cfg FabricConfig) (*Fabric, error) {
	if cfg.LinkRateBitsPerSec == 0 {
		return nil, errors.New("pfc: link rate must be positive")
	}
	if cfg.LinkDelay < 0 || cfg.PFCDelay < 0 {
		return nil, errors.New("pfc: link delays must not be negative")
	}
	if cfg.PFCDelay == 0 {
		cfg.PFCDelay = cfg.LinkDelay
	}
	return &Fabric{
		cfg:     cfg,
		portMap: make(map[int]*Port),
	}, nil
}

// AddPort creates and registers a port. Buffers must be configured for all
// eight classes; UniformBufferConfig is a convenient starting point.
func (f *Fabric) AddPort(cfg PortConfig) (*Port, error) {
	if cfg.ID < 0 {
		return nil, errors.New("pfc: port ID must not be negative")
	}
	if _, exists := f.portMap[cfg.ID]; exists {
		return nil, fmt.Errorf("pfc: port %d already exists", cfg.ID)
	}
	for tc := 0; tc < PFCClassCount; tc++ {
		if err := cfg.Buffers[tc].Validate(); err != nil {
			return nil, fmt.Errorf("pfc: port %d class %d: %w", cfg.ID, tc, err)
		}
	}
	ets, err := NewETS(cfg.ETS)
	if err != nil {
		return nil, fmt.Errorf("pfc: port %d ETS: %w", cfg.ID, err)
	}
	receiver, err := NewPauseReceiver(f.cfg.LinkRateBitsPerSec, cfg.Watchdog)
	if err != nil {
		return nil, fmt.Errorf("pfc: port %d watchdog: %w", cfg.ID, err)
	}
	mac := cfg.MAC
	if mac.IsZero() {
		mac = MAC{0x02, 0x00, 0x00, 0x00, 0x00, byte(cfg.ID)}
	}
	if cfg.EgressRateBitsPerSec == 0 {
		cfg.EgressRateBitsPerSec = f.cfg.LinkRateBitsPerSec
	}
	p := &Port{
		id:       cfg.ID,
		mac:      mac,
		fabric:   f,
		cfg:      cfg,
		receiver: receiver,
		ets:      ets,
	}
	cfg.MAC = mac
	p.cfg = cfg
	for tc := 0; tc < PFCClassCount; tc++ {
		b, err := NewBuffer(cfg.Buffers[tc])
		if err != nil {
			return nil, fmt.Errorf("pfc: port %d class %d buffer: %w", cfg.ID, tc, err)
		}
		p.buffers[tc] = b
	}
	f.portMap[cfg.ID] = p
	f.ports = append(f.ports, p)
	return p, nil
}

// Port returns a registered port by ID.
func (f *Fabric) Port(id int) *Port { return f.portMap[id] }

// Ports returns all registered ports in insertion order.
func (f *Fabric) Ports() []*Port { return append([]*Port(nil), f.ports...) }

// Connect links from's egress to to's ingress. Pass to=-1 to terminate the
// egress at a local sink.
func (f *Fabric) Connect(from, to int) error {
	src := f.portMap[from]
	if src == nil {
		return fmt.Errorf("pfc: unknown source port %d", from)
	}
	if to == -1 {
		src.downstream = nil
		return nil
	}
	dst := f.portMap[to]
	if dst == nil {
		return fmt.Errorf("pfc: unknown destination port %d", to)
	}
	if src.downstream != nil {
		return fmt.Errorf("pfc: port %d already has a downstream link", from)
	}
	if dst.upstream != nil {
		return fmt.Errorf("pfc: port %d already has an upstream link", to)
	}
	src.downstream = dst
	dst.upstream = src
	return nil
}

// TrafficConfig describes a deterministic packet injection stream.
type TrafficConfig struct {
	Port     int
	Class    int
	Packets  int
	Bytes    int
	TTL      int
	Interval time.Duration
	Start    time.Duration
}

// Inject schedules a packet stream. A zero TTL is interpreted as 64 hops.
func (f *Fabric) Inject(cfg TrafficConfig) error {
	p := f.portMap[cfg.Port]
	if p == nil {
		return fmt.Errorf("pfc: unknown injection port %d", cfg.Port)
	}
	if cfg.Class < 0 || cfg.Class >= PFCClassCount {
		return fmt.Errorf("pfc: injection class %d out of range", cfg.Class)
	}
	if cfg.Packets < 0 {
		return errors.New("pfc: packet count must not be negative")
	}
	if cfg.Bytes <= 0 {
		return errors.New("pfc: packet size must be positive")
	}
	if cfg.Interval < 0 {
		return errors.New("pfc: injection interval must not be negative")
	}
	ttl := cfg.TTL
	if ttl <= 0 {
		ttl = 64
	}
	class := cfg.Class
	size := cfg.Bytes
	for i := 0; i < cfg.Packets; i++ {
		at := cfg.Start + time.Duration(i)*cfg.Interval
		f.at(at, func(f *Fabric, now time.Duration) {
			pkt := &Packet{
				ID:        f.nextID,
				Class:     class,
				SizeBytes: size,
				SrcPort:   p.id,
				TTL:       ttl,
			}
			f.nextID++
			p.enqueue(pkt, now)
		})
	}
	return nil
}

// Now returns the current simulation time.
func (f *Fabric) Now() time.Duration { return f.now }

// RunUntil executes all events up to and including until.
func (f *Fabric) RunUntil(until time.Duration) {
	if until < f.now {
		until = f.now
	}
	for len(f.events) > 0 {
		ev := heap.Pop(&f.events).(simEvent)
		if ev.at > until {
			heap.Push(&f.events, ev)
			break
		}
		f.now = ev.at
		ev.fn(f, ev.at)
	}
	f.now = until
}

// RunFor advances the simulation by d.
func (f *Fabric) RunFor(d time.Duration) {
	f.RunUntil(f.now + d)
}

// Events returns a copy of the recorded event log.
func (f *Fabric) Events() []Event {
	return append([]Event(nil), f.eventsLog...)
}

// TotalDrops returns the sum of buffer drops across all ports.
func (f *Fabric) TotalDrops() uint64 {
	var total uint64
	for _, p := range f.ports {
		total += p.stats.TotalDrops()
	}
	return total
}

// TotalDelivered returns the sum of locally delivered packets across all
// ports.
func (f *Fabric) TotalDelivered() uint64 {
	var total uint64
	for _, p := range f.ports {
		total += p.stats.TotalDelivered()
	}
	return total
}

func (f *Fabric) at(at time.Duration, fn func(*Fabric, time.Duration)) {
	if at < f.now {
		at = f.now
	}
	f.seq++
	heap.Push(&f.events, simEvent{at: at, seq: f.seq, fn: fn})
}

func (f *Fabric) record(kind EventKind, port, class int, quanta uint16) {
	if !f.cfg.RecordEvents {
		return
	}
	f.eventsLog = append(f.eventsLog, Event{
		Time:   f.now,
		Kind:   kind,
		Port:   port,
		Class:  class,
		Quanta: quanta,
	})
}

func (p *Port) enqueue(pkt *Packet, now time.Duration) {
	tc := pkt.Class
	if pkt.TTL <= 0 {
		p.stats.Delivered[tc]++
		p.fabric.record(EventDeliver, p.id, tc, 0)
		return
	}
	action, ok := p.buffers[tc].Enqueue(pkt.SizeBytes)
	if !ok {
		p.stats.Drops[tc]++
		p.fabric.record(EventDrop, p.id, tc, 0)
		if src := p.fabric.portMap[pkt.SrcPort]; src != nil {
			if src.receiver.InRecovery(tc, now) {
				src.receiver.ReportDrop(tc)
			}
		}
		return
	}
	p.queue[tc] = append(p.queue[tc], pkt)
	p.stats.Enqueued[tc]++
	if action == BufferXOFF {
		p.assertXOFF(tc, now)
	}
	p.scheduleTX(now)
}

func (p *Port) assertXOFF(tc int, now time.Duration) {
	cfg := p.buffers[tc].Config()
	p.stats.PFCXOFF[tc]++
	p.fabric.record(EventPFCXOFF, p.id, tc, cfg.PauseQuanta)
	p.sendPause(tc, cfg.PauseQuanta, now)
	if p.upstream != nil {
		p.scheduleRefresh(tc, now)
	}
}

func (p *Port) assertXON(tc int, now time.Duration) {
	p.stats.PFCXON[tc]++
	p.fabric.record(EventPFCXON, p.id, tc, 0)
	p.sendPause(tc, 0, now)
	p.refreshGen[tc]++
}

func (p *Port) sendPause(tc int, quanta uint16, now time.Duration) {
	if p.upstream == nil {
		return
	}
	frame := NewPFCFrame(p.mac)
	frame.SetClassPause(tc, quanta)
	upstream := p.upstream
	p.fabric.at(now+p.fabric.cfg.PFCDelay, func(_ *Fabric, at time.Duration) {
		upstream.receivePFC(frame, at)
	})
}

func (p *Port) refreshInterval(tc int) time.Duration {
	cfg := p.buffers[tc].Config()
	d, err := PauseDuration(cfg.PauseQuanta, p.fabric.cfg.LinkRateBitsPerSec)
	if err != nil || d <= 0 {
		return time.Millisecond
	}
	half := d / 2
	if half <= 0 {
		half = d
	}
	if cfg.RefreshInterval > 0 {
		if cfg.RefreshInterval < half {
			return cfg.RefreshInterval
		}
		// A refresh at or after the pause duration would let the receiver
		// resume. Clamp explicit values to the safe half-duration point.
		return half
	}
	return half
}

func (p *Port) scheduleRefresh(tc int, now time.Duration) {
	p.refreshGen[tc]++
	gen := p.refreshGen[tc]
	p.fabric.at(now+p.refreshInterval(tc), func(_ *Fabric, at time.Duration) {
		if gen != p.refreshGen[tc] || !p.buffers[tc].XOFFActive() {
			return
		}
		cfg := p.buffers[tc].Config()
		p.stats.PFCRefresh[tc]++
		p.fabric.record(EventPFCRefresh, p.id, tc, cfg.PauseQuanta)
		p.sendPause(tc, cfg.PauseQuanta, at)
		p.scheduleRefresh(tc, at)
	})
}

func (p *Port) receivePFC(frame PFCFrame, now time.Duration) {
	events := p.receiver.Receive(frame, now)
	p.handlePauseEvents(events)
	p.scheduleWake(now)
	p.scheduleTX(now)
}

func (p *Port) scheduleWake(now time.Duration) {
	deadline, ok := p.receiver.NextDeadline(now)
	if !ok {
		return
	}
	p.wakeGen++
	gen := p.wakeGen
	p.fabric.at(deadline, func(_ *Fabric, at time.Duration) {
		if gen != p.wakeGen {
			return
		}
		p.handlePauseEvents(p.receiver.Tick(at))
		p.scheduleWake(at)
		p.scheduleTX(at)
	})
}

func (p *Port) handlePauseEvents(events []PauseEvent) {
	for _, ev := range events {
		switch ev.Kind {
		case PauseApplied:
			p.stats.PauseReceived[ev.Class]++
			p.fabric.record(EventPauseApplied, p.id, ev.Class, ev.Quanta)
		case PauseReleased:
			p.stats.PauseReceived[ev.Class]++
			p.fabric.record(EventPauseReleased, p.id, ev.Class, 0)
		case PauseExpired:
			p.fabric.record(EventPauseExpired, p.id, ev.Class, 0)
		case PauseIgnored:
			p.stats.PauseIgnored[ev.Class]++
			p.fabric.record(EventPauseIgnored, p.id, ev.Class, ev.Quanta)
		case WatchdogTriggered:
			p.stats.WatchdogTriggers[ev.Class]++
			p.fabric.record(EventWatchdogTriggered, p.id, ev.Class, 0)
		case WatchdogRecovered:
			p.fabric.record(EventWatchdogRecovered, p.id, ev.Class, 0)
		}
	}
}

func (p *Port) scheduleTX(now time.Duration) {
	if p.txBusy {
		return
	}
	var states [PFCClassCount]QueueState
	for tc := 0; tc < PFCClassCount; tc++ {
		if len(p.queue[tc]) == 0 {
			continue
		}
		states[tc] = QueueState{
			Backlogged: true,
			HeadBytes:  p.queue[tc][0].SizeBytes,
			Paused:     p.receiver.Paused(tc, now),
		}
	}
	sel, ok := p.ets.Next(states)
	if !ok {
		return
	}
	tc := sel.Class
	pkt := p.queue[tc][0]
	p.queue[tc] = p.queue[tc][1:]

	action := p.buffers[tc].Dequeue(pkt.SizeBytes)
	if action == BufferXON {
		p.assertXON(tc, now)
	}

	p.stats.TxPackets[tc]++
	p.stats.TxBytes[tc] += uint64(pkt.SizeBytes)
	for other := 0; other < PFCClassCount; other++ {
		if other != tc && p.receiver.Paused(other, now) {
			p.stats.TxWhileOtherPaused[tc]++
			break
		}
	}
	p.fabric.record(EventTx, p.id, tc, 0)

	rate := p.cfg.EgressRateBitsPerSec
	if rate == 0 {
		rate = p.fabric.cfg.LinkRateBitsPerSec
	}
	p.txBusy = true
	p.fabric.at(now+serializationDuration(pkt.SizeBytes, rate), func(_ *Fabric, at time.Duration) {
		p.txBusy = false
		p.completeTX(pkt, at)
	})
}

func (p *Port) completeTX(pkt *Packet, now time.Duration) {
	if p.downstream == nil {
		p.stats.Delivered[pkt.Class]++
		p.fabric.record(EventDeliver, p.id, pkt.Class, 0)
	} else {
		pkt.TTL--
		dst := p.downstream
		if p.fabric.cfg.LinkDelay <= 0 {
			dst.enqueue(pkt, now)
		} else {
			p.fabric.at(now+p.fabric.cfg.LinkDelay, func(_ *Fabric, at time.Duration) {
				dst.enqueue(pkt, at)
			})
		}
	}
	p.scheduleTX(now)
}

func serializationDuration(bytes int, rateBitsPerSec uint64) time.Duration {
	if rateBitsPerSec == 0 {
		return time.Nanosecond
	}
	bits := uint64(bytes) * 8
	const nsPerSecond = uint64(time.Second)
	ns := (bits*nsPerSecond + rateBitsPerSec - 1) / rateBitsPerSec
	if ns < 1 {
		ns = 1
	}
	return time.Duration(ns)
}

type simEvent struct {
	at  time.Duration
	seq uint64
	fn  func(*Fabric, time.Duration)
}

type simEventHeap []simEvent

func (h simEventHeap) Len() int { return len(h) }
func (h simEventHeap) Less(i, j int) bool {
	if h[i].at != h[j].at {
		return h[i].at < h[j].at
	}
	return h[i].seq < h[j].seq
}
func (h simEventHeap) Swap(i, j int) { h[i], h[j] = h[j], h[i] }
func (h *simEventHeap) Push(x any)   { *h = append(*h, x.(simEvent)) }
func (h *simEventHeap) Pop() any {
	old := *h
	n := len(old)
	ev := old[n-1]
	*h = old[:n-1]
	return ev
}
