package ipvs

import (
	"net"
	"strconv"
	"time"
)

// Packet is a simulated inbound packet.
type Packet struct {
	Protocol Protocol
	SrcIP    string
	SrcPort  uint16
	DstIP    string
	DstPort  int32
}

// FlowKey identifies a tracked connection (5-tuple).
type FlowKey struct {
	Protocol Protocol
	SrcIP    string
	SrcPort  uint16
	DstIP    string
	DstPort  int32
}

func flowKeyOf(p Packet) FlowKey {
	return FlowKey{p.Protocol, p.SrcIP, p.SrcPort, p.DstIP, p.DstPort}
}

type flow struct {
	backend  RSKey
	lastSeen time.Time
}

type affinityKey struct {
	VS       VSKey
	ClientIP string
}

type affinityEntry struct {
	backend   RSKey
	expiresAt time.Time
}

// Decision is the outcome of forwarding one packet.
type Decision struct {
	Forward    bool   // false means the packet is dropped (blackhole)
	Backend    string // "ip:port" of the selected real server
	Masquerade bool   // SNAT required for this flow
	Reason     string
}

// DataPlane simulates the node forwarding path: conntrack, session
// affinity, scheduling and graceful termination of backends.
type DataPlane struct {
	Table    *Table
	flows    map[FlowKey]*flow
	affinity map[affinityKey]affinityEntry
	sched    *scheduler
}

// NewDataPlane creates a data plane over the given (possibly empty)
// table.
func NewDataPlane(t *Table) *DataPlane {
	return &DataPlane{
		Table:    t,
		flows:    map[FlowKey]*flow{},
		affinity: map[affinityKey]affinityEntry{},
		sched:    newScheduler(),
	}
}

// Reconcile diffs the desired table against the live table and applies
// the resulting ordered operations, returning them for observability.
func (dp *DataPlane) Reconcile(desired *Table, now time.Time, gracePeriod time.Duration) []Op {
	ops := Diff(desired, dp.Table, now, gracePeriod)
	Apply(dp.Table, ops)
	return ops
}

// HandlePacket resolves the forwarding decision for one packet.
func (dp *DataPlane) HandlePacket(pkt Packet, now time.Time) Decision {
	vsKey := VSKey{Address: pkt.DstIP, Port: pkt.DstPort, Protocol: pkt.Protocol}
	vs, ok := dp.Table.VirtualServers[vsKey]
	if !ok {
		return Decision{Reason: "no-virtual-server"}
	}

	// Established flows keep their backend even at weight 0, so long
	// connections survive endpoint termination.
	fk := flowKeyOf(pkt)
	if f, ok := dp.flows[fk]; ok {
		rs := dp.Table.RealServers[f.backend]
		if rs == nil {
			delete(dp.flows, fk)
			return Decision{Reason: "backend-removed"}
		}
		f.lastSeen = now
		return Decision{Forward: true, Backend: endpointString(rs.Key), Masquerade: rs.Masquerade, Reason: "established"}
	}

	var chosen *RealServer
	if vs.AffinityTimeout > 0 {
		chosen = dp.lookupAffinity(vs, pkt.SrcIP, now)
	}
	if chosen == nil {
		cands := eligibleRS(dp.Table, vsKey)
		if len(cands) == 0 {
			// Local policy with no local endpoints: blackhole.
			return Decision{Reason: "no-eligible-backend"}
		}
		chosen = dp.sched.pick(vs, cands)
		if vs.AffinityTimeout > 0 {
			dp.affinity[affinityKey{vsKey, pkt.SrcIP}] = affinityEntry{
				backend:   chosen.Key,
				expiresAt: now.Add(vs.AffinityTimeout),
			}
		}
	}

	dp.flows[fk] = &flow{backend: chosen.Key, lastSeen: now}
	chosen.ActiveConns++
	return Decision{Forward: true, Backend: endpointString(chosen.Key), Masquerade: chosen.Masquerade, Reason: "new"}
}

// lookupAffinity returns the pinned backend for a client when the
// affinity entry is still valid and the backend remains healthy
// (weight > 0, not terminating). Otherwise the entry is dropped so the
// caller re-selects a healthy backend.
func (dp *DataPlane) lookupAffinity(vs *VirtualServer, clientIP string, now time.Time) *RealServer {
	ak := affinityKey{vs.Key, clientIP}
	ent, ok := dp.affinity[ak]
	if !ok {
		return nil
	}
	if !now.Before(ent.expiresAt) {
		delete(dp.affinity, ak)
		return nil
	}
	rs := dp.Table.RealServers[ent.backend]
	if rs == nil || rs.Weight <= 0 || rs.Terminating {
		delete(dp.affinity, ak)
		return nil
	}
	// Refresh the stickiness window on use, mirroring IPVS persistence.
	dp.affinity[ak] = affinityEntry{backend: ent.backend, expiresAt: now.Add(vs.AffinityTimeout)}
	return rs
}

// CloseFlow tears down a tracked connection.
func (dp *DataPlane) CloseFlow(fk FlowKey) bool {
	f, ok := dp.flows[fk]
	if !ok {
		return false
	}
	if rs := dp.Table.RealServers[f.backend]; rs != nil {
		rs.ActiveConns--
		rs.InactiveConns++
	}
	delete(dp.flows, fk)
	return true
}

// FlowBackend reports the backend of a tracked flow, for observability.
func (dp *DataPlane) FlowBackend(fk FlowKey) (RSKey, bool) {
	f, ok := dp.flows[fk]
	if !ok {
		return RSKey{}, false
	}
	return f.backend, true
}

// AffinityExpiry reports when the ClientIP affinity entry for a client
// on a VS expires.
func (dp *DataPlane) AffinityExpiry(vs VSKey, clientIP string) (time.Time, bool) {
	ent, ok := dp.affinity[affinityKey{vs, clientIP}]
	if !ok {
		return time.Time{}, false
	}
	return ent.expiresAt, true
}

// ActiveConns reports the live connection count of a real server.
func (dp *DataPlane) ActiveConns(key RSKey) int32 {
	if rs := dp.Table.RealServers[key]; rs != nil {
		return rs.ActiveConns
	}
	return 0
}

func endpointString(k RSKey) string {
	return net.JoinHostPort(k.Address, strconv.Itoa(int(k.Port)))
}
