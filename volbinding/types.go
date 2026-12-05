// Package volbinding implements an embeddable WaitForFirstConsumer storage
// binding solver for a container scheduler. It mirrors the responsibilities of
// the Kubernetes VolumeBinding scheduling plugin:

//   - Filter: jointly solve every PVC referenced by a Pod (bound PV node
//     affinity, static PV best-fit combination matching and dynamic
//     provisioning quota/topology checks) against a candidate node.
//   - Score: rank feasible nodes by remaining storage balance and existing
//     local volume affinity.
//   - Reserve/Unreserve: atomically lock static PV occupancy and dynamic pool
//     quota, with full rollback on later binding/startup failure.
package volbinding

import "fmt"

// Well-known topology label keys, mirroring the Kubernetes well-known labels.
const (
	LabelZone     = "topology.kubernetes.io/zone"
	LabelHostname = "kubernetes.io/hostname"
)

// AccessMode is a simplified subset of Kubernetes PV/PVC access modes.
type AccessMode string

const (
	ModeROX AccessMode = "ReadOnlyMany"
	ModeRWO AccessMode = "ReadWriteOnce"
	ModeRWX AccessMode = "ReadWriteMany"
)

// BindingMode mirrors StorageClass.VolumeBindingMode.
type BindingMode string

const (
	BindingImmediate            BindingMode = "Immediate"
	BindingWaitForFirstConsumer BindingMode = "WaitForFirstConsumer"
)

// SelectorOperator enumerates the supported label selector operators.
type SelectorOperator string

const (
	SelectorOpIn           SelectorOperator = "In"
	SelectorOpNotIn        SelectorOperator = "NotIn"
	SelectorOpExists       SelectorOperator = "Exists"
	SelectorOpDoesNotExist SelectorOperator = "DoesNotExist"
)

// LabelSelectorRequirement is one AND-ed label selector expression.
type LabelSelectorRequirement struct {
	Key      string
	Operator SelectorOperator
	Values   []string
}

// NodeAffinity constrains a volume (or storage pool) to nodes whose labels
// match every required expression.
type NodeAffinity struct {
	Required []LabelSelectorRequirement
}

// ClaimKey uniquely identifies a PVC.
type ClaimKey struct {
	Namespace string
	Name      string
}

func (k ClaimKey) String() string {
	return k.Namespace + "/" + k.Name
}

// PodKey uniquely identifies a Pod.
type PodKey struct {
	Namespace string
	Name      string
}

func (k PodKey) String() string {
	return k.Namespace + "/" + k.Name
}

// Node is a schedulable node carrying its topology labels.
type Node struct {
	Name   string
	Labels map[string]string
}

// PersistentVolume is an available or bound static volume.
type PersistentVolume struct {
	Name         string
	Capacity     int64 // bytes
	AccessModes  []AccessMode
	StorageClass string
	// NodeAffinity, when non-nil, pins the PV to a node topology (local disk /
	// zonal volume). Nil means topology-agnostic.
	NodeAffinity *NodeAffinity
	// Optional pre-binding to a specific PVC. When set, only that claim may use
	// the PV.
	ClaimName      string
	ClaimNamespace string
}

// PersistentVolumeClaim is a storage request referenced by a Pod.
type PersistentVolumeClaim struct {
	Name         string
	Namespace    string
	StorageClass string
	Size         int64 // bytes
	AccessModes  []AccessMode
	// BoundPVName is non-empty when the PVC is already bound to a PV.
	BoundPVName string
}

// Key returns the claim's unique key.
func (p *PersistentVolumeClaim) Key() ClaimKey {
	return ClaimKey{Namespace: p.Namespace, Name: p.Name}
}

// PodVolume references one PVC from a Pod, optionally mounted read-only.
type PodVolume struct {
	Name      string
	ClaimName string
	// Namespace of the PVC; empty means the Pod namespace.
	Namespace string
	// ReadOnly marks every mount of this claim as read-only, allowing a ROX PV
	// to be shared across Pods.
	ReadOnly bool
}

// Pod is the scheduling unit.
type Pod struct {
	Name      string
	Namespace string
	Volumes   []PodVolume
}

// Key returns the pod's unique key.
func (p *Pod) Key() PodKey {
	return PodKey{Namespace: p.Namespace, Name: p.Name}
}

// StorageClass describes provisioning behaviour for a class.
type StorageClass struct {
	Name        string
	BindingMode BindingMode
	// AllowedTopologies restricts dynamic provisioning to matching nodes. Nil
	// means provisioning is allowed on every node.
	AllowedTopologies []LabelSelectorRequirement
}

// StoragePool is a quota-tracked dynamic-provisioning storage pool pinned to a
// topology (for example a per-zone local disk pool).
type StoragePool struct {
	Name         string
	StorageClass string
	Capacity     int64 // bytes
	// Topology restricts which nodes may consume this pool.
	Topology []LabelSelectorRequirement
}

// StaticBinding records a chosen static PV and the access mode selected for it.
type StaticBinding struct {
	PVName     string
	AccessMode AccessMode
}

// DynamicBinding records a chosen storage pool for on-demand provisioning.
type DynamicBinding struct {
	PoolName string
	Size     int64
}

// ClaimPlan is the per-PVC decision inside a BindingPlan. For an already bound
// PVC only BoundPVName is set.
type ClaimPlan struct {
	Claim       ClaimKey
	Size        int64
	Static      *StaticBinding
	Dynamic     *DynamicBinding
	BoundPVName string
}

// BindingPlan is the joint binding solution for one Pod on one node.
type BindingPlan struct {
	Pod    PodKey
	Node   string
	Claims []ClaimPlan
}

func (p *BindingPlan) claim(key ClaimKey) *ClaimPlan {
	for i := range p.Claims {
		if p.Claims[i].Claim == key {
			return &p.Claims[i]
		}
	}
	return nil
}

// Sentinel errors. Callers should use errors.Is to classify failures.
var (
	// ErrUnschedulable wraps every per-node Filter rejection.
	ErrUnschedulable = fmt.Errorf("volbinding: unschedulable")
	// ErrConflict indicates a Reserve-time contention (PV already locked or
	// pool quota exhausted by a concurrent Pod).
	ErrConflict = fmt.Errorf("volbinding: reservation conflict")
	// ErrAlreadyReserved is returned when a Pod is reserved twice.
	ErrAlreadyReserved = fmt.Errorf("volbinding: pod already reserved")
)
