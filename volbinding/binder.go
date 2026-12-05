package volbinding

import (
	"errors"
	"fmt"
	"sort"
	"sync"
)

// Binder is the thread-safe storage binding engine embedded by a scheduler.
// All exported methods are safe for concurrent use; scheduling decisions for
// distinct Pods may run in parallel while reservation state stays atomic.
type Binder struct {
	mu sync.RWMutex

	nodes        map[string]*Node
	pvs          map[string]*PersistentVolume
	claims       map[ClaimKey]*PersistentVolumeClaim
	classes      map[string]*StorageClass
	pools        map[string]*StoragePool
	reservedPods map[PodKey]*reservation

	// pvOwner maps a static PV to the Pod currently holding it. For exclusive
	// access modes only one owner may exist. A ROX PV keeps one entry per
	// sharing Pod and is reference counted.
	pvOwners map[string]map[PodKey]bool
	// poolUsed tracks already reserved dynamic capacity per pool, including
	// the share owned by each Pod for rollback.
	poolUsed map[string]int64
	// podPoolUsage records each Pod's contribution to every pool.
	podPoolUsage map[PodKey]map[string]int64
}

type reservation struct {
	pod  PodKey
	node string
	// static PV name -> selected access mode, for ROX refcount / rollback.
	static map[string]AccessMode
}

// NewBinder creates an empty Binder.
func NewBinder() *Binder {
	return &Binder{
		nodes:        make(map[string]*Node),
		pvs:          make(map[string]*PersistentVolume),
		claims:       make(map[ClaimKey]*PersistentVolumeClaim),
		classes:      make(map[string]*StorageClass),
		pools:        make(map[string]*StoragePool),
		reservedPods: make(map[PodKey]*reservation),
		pvOwners:     make(map[string]map[PodKey]bool),
		poolUsed:     make(map[string]int64),
		podPoolUsage: make(map[PodKey]map[string]int64),
	}
}

// AddNode registers or replaces a node.
func (b *Binder) AddNode(n *Node) {
	b.mu.Lock()
	defer b.mu.Unlock()
	cp := *n
	cp.Labels = cloneLabels(n.Labels)
	b.nodes[cp.Name] = &cp
}

// RemoveNode drops a node registration.
func (b *Binder) RemoveNode(name string) {
	b.mu.Lock()
	defer b.mu.Unlock()
	delete(b.nodes, name)
}

// AddPV registers or replaces a static PV.
func (b *Binder) AddPV(pv *PersistentVolume) {
	b.mu.Lock()
	defer b.mu.Unlock()
	cp := *pv
	cp.AccessModes = append([]AccessMode(nil), pv.AccessModes...)
	b.pvs[cp.Name] = &cp
}

// RemovePV drops a static PV registration.
func (b *Binder) RemovePV(name string) {
	b.mu.Lock()
	defer b.mu.Unlock()
	delete(b.pvs, name)
}

// AddPVC registers or replaces a claim.
func (b *Binder) AddPVC(pvc *PersistentVolumeClaim) {
	b.mu.Lock()
	defer b.mu.Unlock()
	cp := *pvc
	cp.AccessModes = append([]AccessMode(nil), pvc.AccessModes...)
	b.claims[pvc.Key()] = &cp
}

// RemovePVC drops a claim registration.
func (b *Binder) RemovePVC(key ClaimKey) {
	b.mu.Lock()
	defer b.mu.Unlock()
	delete(b.claims, key)
}

// AddStorageClass registers or replaces a storage class.
func (b *Binder) AddStorageClass(sc *StorageClass) {
	b.mu.Lock()
	defer b.mu.Unlock()
	cp := *sc
	cp.AllowedTopologies = append([]LabelSelectorRequirement(nil), sc.AllowedTopologies...)
	b.classes[cp.Name] = &cp
}

// RemoveStorageClass drops a storage class registration.
func (b *Binder) RemoveStorageClass(name string) {
	b.mu.Lock()
	defer b.mu.Unlock()
	delete(b.classes, name)
}

// AddStoragePool registers or replaces a dynamic storage pool.
func (b *Binder) AddStoragePool(pool *StoragePool) {
	b.mu.Lock()
	defer b.mu.Unlock()
	cp := *pool
	cp.Topology = append([]LabelSelectorRequirement(nil), pool.Topology...)
	b.pools[cp.Name] = &cp
}

// RemoveStoragePool drops a dynamic storage pool registration.
func (b *Binder) RemoveStoragePool(name string) {
	b.mu.Lock()
	defer b.mu.Unlock()
	delete(b.pools, name)
}

// PoolUsed reports the currently reserved bytes in a pool.
func (b *Binder) PoolUsed(poolName string) int64 {
	b.mu.RLock()
	defer b.mu.RUnlock()
	return b.poolUsed[poolName]
}

// PVOwner returns the Pod key holding an exclusively reserved PV, or false.
// A ROX PV may be shared; use IsPVReserved for the general case.
func (b *Binder) PVOwner(pvName string) (PodKey, bool) {
	b.mu.RLock()
	defer b.mu.RUnlock()
	for owner := range b.pvOwners[pvName] {
		return owner, true
	}
	return PodKey{}, false
}

// IsPVReserved reports whether any Pod currently holds the PV.
func (b *Binder) IsPVReserved(pvName string) bool {
	b.mu.RLock()
	defer b.mu.RUnlock()
	return len(b.pvOwners[pvName]) > 0
}

// IsReserved reports whether the Pod currently holds any reservation.
func (b *Binder) IsReserved(pod PodKey) bool {
	b.mu.RLock()
	defer b.mu.RUnlock()
	_, ok := b.reservedPods[pod]
	return ok
}

func cloneLabels(in map[string]string) map[string]string {
	out := make(map[string]string, len(in))
	for k, v := range in {
		out[k] = v
	}
	return out
}

// matchRequirement checks a single label selector expression against labels.
func matchRequirement(req LabelSelectorRequirement, labels map[string]string) bool {
	value, present := labels[req.Key]
	switch req.Operator {
	case SelectorOpExists:
		return present
	case SelectorOpDoesNotExist:
		return !present
	case SelectorOpIn:
		if !present {
			return false
		}
		for _, allowed := range req.Values {
			if value == allowed {
				return true
			}
		}
		return false
	case SelectorOpNotIn:
		if !present {
			return true
		}
		for _, denied := range req.Values {
			if value == denied {
				return false
			}
		}
		return true
	default:
		return false
	}
}

// matchAll reports whether every requirement is satisfied by labels. An empty
// requirement set always matches.
func matchAll(reqs []LabelSelectorRequirement, labels map[string]string) bool {
	for _, req := range reqs {
		if !matchRequirement(req, labels) {
			return false
		}
	}
	return true
}

func affinityMatches(affinity *NodeAffinity, labels map[string]string) bool {
	if affinity == nil {
		return true
	}
	return matchAll(affinity.Required, labels)
}

// supportsMode reports whether a PV offers the requested access mode.
func supportsMode(modes []AccessMode, want AccessMode) bool {
	for _, mode := range modes {
		if mode == want {
			return true
		}
	}
	return false
}

// selectedAccessMode picks the mode used for a claim on a PV. A read-only
// mount selects ROX when the PV offers it; otherwise the claim's first mode
// is used.
func selectedAccessMode(pv *PersistentVolume, pvc *PersistentVolumeClaim, readOnly bool) (AccessMode, bool) {
	if readOnly && supportsMode(pv.AccessModes, ModeROX) {
		return ModeROX, true
	}
	for _, mode := range pvc.AccessModes {
		if supportsMode(pv.AccessModes, mode) {
			return mode, true
		}
	}
	return "", false
}

// referencedClaims resolves and de-duplicates the PVCs mounted by a Pod.
func (b *Binder) referencedClaims(pod *Pod) ([]*PersistentVolumeClaim, map[ClaimKey]bool, error) {
	seen := make(map[ClaimKey]bool)
	var claims []*PersistentVolumeClaim
	var readOnly = make(map[ClaimKey]bool)
	for _, vol := range pod.Volumes {
		ns := vol.Namespace
		if ns == "" {
			ns = pod.Namespace
		}
		key := ClaimKey{Namespace: ns, Name: vol.ClaimName}
		pvc, ok := b.claims[key]
		if !ok {
			return nil, nil, fmt.Errorf("%w: pod %s references missing PVC %s", ErrUnschedulable, pod.Key(), key)
		}
		if !seen[key] {
			seen[key] = true
			readOnly[key] = vol.ReadOnly
			claims = append(claims, pvc)
		} else if !vol.ReadOnly {
			// Any read-write mount upgrades the whole claim to read-write.
			readOnly[key] = false
		}
	}
	return claims, readOnly, nil
}

// unsched builds a wrapped ErrUnschedulable rejection.
func unsched(format string, args ...any) error {
	return fmt.Errorf("%w: %s", ErrUnschedulable, fmt.Sprintf(format, args...))
}

// Filter evaluates whether pod can be placed on node and, when it can, returns
// the joint BindingPlan. The returned plan is a snapshot: it must be committed
// through Reserve before it is considered locked.
func (b *Binder) Filter(pod *Pod, nodeName string) (*BindingPlan, error) {
	b.mu.RLock()
	defer b.mu.RUnlock()

	node, ok := b.nodes[nodeName]
	if !ok {
		return nil, unsched("unknown node %q", nodeName)
	}

	claims, readOnly, err := b.referencedClaims(pod)
	if err != nil {
		return nil, err
	}

	plan := &BindingPlan{Pod: pod.Key(), Node: nodeName}

	var delayed []*PersistentVolumeClaim
	for _, pvc := range claims {
		key := pvc.Key()
		switch {
		case pvc.BoundPVName != "":
			pv, ok := b.pvs[pvc.BoundPVName]
			if !ok {
				return nil, unsched("claim %s bound to missing PV %s", key, pvc.BoundPVName)
			}
			if !affinityMatches(pv.NodeAffinity, node.Labels) {
				return nil, unsched("bound PV %s node affinity incompatible with node %s", pv.Name, nodeName)
			}
			plan.Claims = append(plan.Claims, ClaimPlan{Claim: key, Size: pvc.Size, BoundPVName: pv.Name})
		default:
			sc, ok := b.classes[pvc.StorageClass]
			if !ok {
				return nil, unsched("claim %s uses unknown StorageClass %q", key, pvc.StorageClass)
			}
			if sc.BindingMode == BindingImmediate {
				// Immediate-mode claims are provisioned/bound before
				// scheduling; only the class topology must still admit the
				// node so mixed mounts stay consistent.
				if len(sc.AllowedTopologies) > 0 && !matchAll(sc.AllowedTopologies, node.Labels) {
					return nil, unsched("immediate claim %s StorageClass %q topology rejects node %s", key, sc.Name, nodeName)
				}
				plan.Claims = append(plan.Claims, ClaimPlan{Claim: key, Size: pvc.Size})
			} else {
				delayed = append(delayed, pvc)
			}
		}
	}

	if len(delayed) > 0 {
		solved, err := b.solveDelayed(delayed, readOnly, node)
		if err != nil {
			return nil, err
		}
		plan.Claims = append(plan.Claims, solved...)
	}

	// Stable claim order makes plans deterministic for callers and tests.
	sort.SliceStable(plan.Claims, func(i, j int) bool {
		if plan.Claims[i].Claim.Namespace != plan.Claims[j].Claim.Namespace {
			return plan.Claims[i].Claim.Namespace < plan.Claims[j].Claim.Namespace
		}
		return plan.Claims[i].Claim.Name < plan.Claims[j].Claim.Name
	})
	return plan, nil
}

// FilterNodes runs Filter against every registered node and returns feasible
// node names mapped to their plans. Nodes that reject the Pod are omitted.
func (b *Binder) FilterNodes(pod *Pod) map[string]*BindingPlan {
	b.mu.RLock()
	names := make([]string, 0, len(b.nodes))
	for name := range b.nodes {
		names = append(names, name)
	}
	b.mu.RUnlock()
	sort.Strings(names)

	feasible := make(map[string]*BindingPlan)
	for _, name := range names {
		plan, err := b.Filter(pod, name)
		if err == nil {
			feasible[name] = plan
		} else if !errors.Is(err, ErrUnschedulable) {
			// Configuration errors are not node-specific; stop evaluating.
			return feasible
		}
	}
	return feasible
}
