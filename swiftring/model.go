package swiftring

import (
	"errors"
	"fmt"
	"hash/fnv"
)

// Sentinel errors returned by the builder.
var (
	ErrDeviceNotFound = errors.New("swiftring: device not found")
	ErrDeviceExists   = errors.New("swiftring: device id already exists")
	ErrRemovedDevice  = errors.New("swiftring: cannot modify a removed device")
	ErrNoPlaceable    = errors.New("swiftring: no active device with positive weight")
	ErrInvalidConfig  = errors.New("swiftring: invalid ring configuration")
)

// DomainLevel identifies a tier of the Region -> Zone -> Server -> Device
// failure-domain hierarchy. Smaller values denote broader domains: two
// replicas sharing a Region are in a stronger conflict than two replicas
// sharing only a Server.
type DomainLevel int

const (
	// DomainRegion is the broadest failure domain (a whole region).
	DomainRegion DomainLevel = iota
	// DomainZone is an availability zone inside a region.
	DomainZone
	// DomainServer is a physical/storage server inside a zone.
	DomainServer
	// DomainDevice is a single disk inside a server.
	DomainDevice
	// DomainNone means the two devices share no topology domain.
	DomainNone
)

// String returns the canonical tier name.
func (l DomainLevel) String() string {
	switch l {
	case DomainRegion:
		return "Region"
	case DomainZone:
		return "Zone"
	case DomainServer:
		return "Server"
	case DomainDevice:
		return "Device"
	default:
		return "None"
	}
}

// Topology is the four-level failure-domain coordinate of a physical disk.
type Topology struct {
	Region string
	Zone   string
	Server string
	Device string
}

// RegionKey returns the region domain key.
func (t Topology) RegionKey() string { return t.Region }

// ZoneKey returns the globally unique zone domain key.
func (t Topology) ZoneKey() string {
	return t.Region + "\x00" + t.Zone
}

// ServerKey returns the globally unique server domain key.
func (t Topology) ServerKey() string {
	return t.Region + "\x00" + t.Zone + "\x00" + t.Server
}

// DeviceKey returns the globally unique device domain key.
func (t Topology) DeviceKey() string {
	return t.Region + "\x00" + t.Zone + "\x00" + t.Server + "\x00" + t.Device
}

// SharedLevel returns the deepest hierarchy level shared by a and b. It
// returns DomainNone when the devices live in different regions.
func SharedLevel(a, b Topology) DomainLevel {
	if a.Region == b.Region && a.Zone == b.Zone && a.Server == b.Server && a.Device == b.Device {
		return DomainDevice
	}
	if a.Region == b.Region && a.Zone == b.Zone && a.Server == b.Server {
		return DomainServer
	}
	if a.Region == b.Region && a.Zone == b.Zone {
		return DomainZone
	}
	if a.Region == b.Region {
		return DomainRegion
	}
	return DomainNone
}

// DeviceState is the lifecycle state of a ring device.
type DeviceState int

const (
	// DeviceActive devices have positive weight and may receive new replicas.
	DeviceActive DeviceState = iota
	// DeviceDraining devices had their weight zeroed. They still hold existing
	// replicas but are excluded from new placement; their data is migrated out
	// by cooldown-gated rebalances.
	DeviceDraining
	// DeviceRemoved devices were explicitly deleted from the cluster. Any
	// partition still referencing one is migrated immediately (forced),
	// bypassing the cooldown lock.
	DeviceRemoved
)

// String returns the state name.
func (s DeviceState) String() string {
	switch s {
	case DeviceActive:
		return "active"
	case DeviceDraining:
		return "draining"
	case DeviceRemoved:
		return "removed"
	default:
		return "unknown"
	}
}

// Device is a single physical disk (or virtual storage endpoint) in the ring.
type Device struct {
	ID       int
	Name     string
	Topology Topology
	Weight   float64
	State    DeviceState
}

// Alive reports whether the device is still part of the ring (not removed).
func (d Device) Alive() bool { return d.State != DeviceRemoved }

// Placeable reports whether the device may receive new replicas.
func (d Device) Placeable() bool { return d.State == DeviceActive && d.Weight > 0 }

// String renders a compact human-readable device coordinate.
func (d Device) String() string {
	if d.Name != "" {
		return fmt.Sprintf("dev#%d(%s, w=%.3f, %s)", d.ID, d.Name, d.Weight, d.State)
	}
	t := d.Topology
	return fmt.Sprintf("dev#%d(%s/%s/%s/%s, w=%.3f, %s)",
		d.ID, t.Region, t.Zone, t.Server, t.Device, d.Weight, d.State)
}

// splitMix64 is the deterministic SplitMix64 finalizer used for stable
// pseudo-random ordering (fractional-row selection and handoff ranks).
func splitMix64(x uint64) uint64 {
	x += 0x9e3779b97f4a7c15
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9
	x = (x ^ (x >> 27)) * 0x94d049bb133111eb
	return x ^ (x >> 31)
}

// stableHash returns a non-cryptographic deterministic hash of parts.
func stableHash(parts ...string) uint64 {
	h := fnv.New64a()
	for i, p := range parts {
		if i > 0 {
			_, _ = h.Write([]byte{0})
		}
		_, _ = h.Write([]byte(p))
	}
	return h.Sum64()
}
