package eviction

// QoSClass is the Kubernetes pod Quality-of-Service class. The eviction
// rankers do not sort by QoS directly (Kubelet ranks by request-exceedance,
// priority and excess usage); QoS is derived metadata that explains why
// BestEffort pods land in the first eviction group.
type QoSClass string

const (
	// QoSBestEffort: every container has neither memory (nor CPU) request nor
	// limit. Memory request sums to zero, so any positive usage exceeds it.
	QoSBestEffort QoSClass = "BestEffort"
	// QoSBurstable: at least one container has a request or limit but the pod
	// is not Guaranteed.
	QoSBurstable QoSClass = "Burstable"
	// QoSGuaranteed: every container has equal non-zero memory request and
	// limit (the package derives the memory-only subset of the rule).
	QoSGuaranteed QoSClass = "Guaranteed"
)

// PodPhase is the lifecycle phase of a pod.
type PodPhase string

const (
	PhaseUnknown   PodPhase = "Unknown"
	PhasePending   PodPhase = "Pending"
	PhaseRunning   PodPhase = "Running"
	PhaseSucceeded PodPhase = "Succeeded"
	PhaseFailed    PodPhase = "Failed"
)

// DefaultTerminationGraceSeconds is the Kubernetes default termination grace
// period when a pod does not specify terminationGracePeriodSeconds.
const DefaultTerminationGraceSeconds int64 = 30

// Critical priority thresholds from the Kubernetes priority classes. Pods at
// or above SystemClusterCriticalPriority are treated as critical system
// workloads and are exempt from node-pressure eviction.
const (
	SystemClusterCriticalPriority int32 = 2000000000
	SystemNodeCriticalPriority    int32 = 2000000002
)

// ExemptionReason explains why a pod is not an eviction candidate.
type ExemptionReason string

const (
	ExemptNone     ExemptionReason = ""
	ExemptStatic   ExemptionReason = "static-pod"
	ExemptCritical ExemptionReason = "critical-system-pod"
	ExemptInactive ExemptionReason = "inactive-or-terminating-pod"
)

// ContainerUsage is the per-container resource accounting sampled from the
// node runtime (cgroup/Stats API equivalents). All byte/count fields are
// aggregated across the pod's containers by Pod.Metrics.
type ContainerUsage struct {
	// Name is the container name (used only for diagnostics).
	Name string
	// MemoryRequestBytes is the container's memory request in bytes.
	MemoryRequestBytes int64
	// MemoryLimitBytes is the container's memory limit in bytes.
	MemoryLimitBytes int64
	// MemoryUsageBytes is the observed memory usage (working set preferred)
	// in bytes.
	MemoryUsageBytes int64
	// WritableLayerBytes is the container's writable layer / rootfs usage on
	// the image or container filesystem.
	WritableLayerBytes int64
	// LogsBytes is the container's log consumption on the node filesystem.
	LogsBytes int64
	// InodesUsed is the number of inodes consumed by the container.
	InodesUsed int64
	// PIDs is the number of processes/threads owned by the container.
	PIDs int64
}

// VolumeUsage describes a pod volume's local resource consumption.
type VolumeUsage struct {
	// Name is the volume name.
	Name string
	// EmptyDirBytes is the bytes consumed by an emptyDir volume.
	EmptyDirBytes int64
	// LocalBytes is the bytes consumed by a local/persistent volume backed by
	// the node filesystem (hostPath or local PV).
	LocalBytes int64
}

// Pod is the eviction-relevant projection of a Kubernetes pod.
type Pod struct {
	// UID is the unique pod identifier.
	UID string
	// Namespace and Name identify the pod for logs and decisions.
	Namespace string
	Name      string
	// Priority is the resolved pod priority value (default 0).
	Priority int32
	// QoS optionally pins the QoS class. When empty it is derived from the
	// container memory requests/limits via EffectiveQoS.
	QoS QoSClass
	// Static marks a static/manifest pod managed directly by the node agent.
	Static bool
	// Critical marks an explicitly critical system pod (e.g. the critical-pod
	// annotation or a node-agent component). Priority-based detection also
	// applies.
	Critical bool
	// Phase is the pod phase; empty is treated as Running.
	Phase PodPhase
	// Deleting is true when the pod has a deletion timestamp.
	Deleting bool
	// TerminationGracePeriodSeconds overrides the pod's termination grace
	// period; nil means the Kubernetes default of 30 seconds.
	TerminationGracePeriodSeconds *int64
	// Containers are all containers (application and sidecar/init as reported)
	// whose usage is summed.
	Containers []ContainerUsage
	// Volumes are the pod's emptyDir/local volumes accounted on nodefs.
	Volumes []VolumeUsage
}

// Key returns a stable identifier for the pod.
func (p *Pod) Key() string {
	if p == nil {
		return ""
	}
	if p.UID != "" {
		return string(p.UID)
	}
	if p.Namespace != "" || p.Name != "" {
		return p.Namespace + "/" + p.Name
	}
	return p.Name
}

// DisplayName returns namespace/name when available.
func (p *Pod) DisplayName() string {
	if p == nil {
		return ""
	}
	if p.Namespace != "" && p.Name != "" {
		return p.Namespace + "/" + p.Name
	}
	return p.Name
}

// EffectiveQoS returns the explicitly configured QoS or derives it from the
// container memory requests and limits using the Kubernetes memory rule.
func (p *Pod) EffectiveQoS() QoSClass {
	if p != nil && p.QoS != "" {
		return p.QoS
	}
	if p == nil {
		return QoSBestEffort
	}
	return DeriveQoS(p.Containers)
}

// DeriveQoS classifies containers by the memory-only QoS rule:
//   - Guaranteed: at least one container and every container has a positive
//     memory request equal to its memory limit;
//   - BestEffort: every container has zero request and zero limit;
//   - Burstable: everything else.
func DeriveQoS(containers []ContainerUsage) QoSClass {
	if len(containers) == 0 {
		return QoSBestEffort
	}
	allGuaranteed := true
	allBestEffort := true
	for _, container := range containers {
		if container.MemoryRequestBytes > 0 && container.MemoryRequestBytes == container.MemoryLimitBytes {
			// guaranteed for this container on the memory axis
		} else {
			allGuaranteed = false
		}
		if container.MemoryRequestBytes != 0 || container.MemoryLimitBytes != 0 {
			allBestEffort = false
		}
	}
	switch {
	case allGuaranteed:
		return QoSGuaranteed
	case allBestEffort:
		return QoSBestEffort
	default:
		return QoSBurstable
	}
}

// PodMetrics is the aggregated resource accounting for one pod.
type PodMetrics struct {
	// MemoryUsage is the sum of all container memory usage (bytes).
	MemoryUsage int64
	// MemoryRequest is the sum of all container memory requests (bytes).
	MemoryRequest int64
	// MemoryExcess is MemoryUsage - MemoryRequest; positive means the pod is
	// consuming beyond its request.
	MemoryExcess int64
	// ImageFSUsage is the sum of container writable layer bytes.
	ImageFSUsage int64
	// LogsUsage is the sum of container log bytes.
	LogsUsage int64
	// EmptyDirUsage is the sum of emptyDir volume bytes.
	EmptyDirUsage int64
	// LocalVolumeUsage is the sum of local/hostPath volume bytes.
	LocalVolumeUsage int64
	// NodeFSUsage is the total nodefs consumption: writable layers plus logs
	// plus emptyDir and local volumes.
	NodeFSUsage int64
	// InodesUsed is the sum of consumed inodes across containers.
	InodesUsed int64
	// PIDs is the sum of process counts across containers.
	PIDs int64
}

// Metrics aggregates every container and volume of the pod. Multi-container
// pods are summed here so rankers see whole-pod consumption.
func (p *Pod) Metrics() PodMetrics {
	var metrics PodMetrics
	if p == nil {
		return metrics
	}
	for _, container := range p.Containers {
		metrics.MemoryUsage += container.MemoryUsageBytes
		metrics.MemoryRequest += container.MemoryRequestBytes
		metrics.ImageFSUsage += container.WritableLayerBytes
		metrics.LogsUsage += container.LogsBytes
		metrics.InodesUsed += container.InodesUsed
		metrics.PIDs += container.PIDs
	}
	for _, volume := range p.Volumes {
		metrics.EmptyDirUsage += volume.EmptyDirBytes
		metrics.LocalVolumeUsage += volume.LocalBytes
	}
	metrics.MemoryExcess = metrics.MemoryUsage - metrics.MemoryRequest
	metrics.NodeFSUsage = metrics.ImageFSUsage + metrics.LogsUsage +
		metrics.EmptyDirUsage + metrics.LocalVolumeUsage
	return metrics
}

// TerminationGraceSeconds returns the pod's termination grace period in
// seconds, defaulting to 30 when unset. Negative explicit values are clamped
// to zero.
func (p *Pod) TerminationGraceSeconds() int64 {
	if p == nil || p.TerminationGracePeriodSeconds == nil {
		return DefaultTerminationGraceSeconds
	}
	if *p.TerminationGracePeriodSeconds < 0 {
		return 0
	}
	return *p.TerminationGracePeriodSeconds
}

// EvictionEligible reports whether the pod may be selected for eviction and,
// when it may not, the reason. Static pods and critical system pods are exempt
// by policy; succeeded/failed or already-deleting pods are inactive.
func (p *Pod) EvictionEligible() (bool, ExemptionReason) {
	if p == nil {
		return false, ExemptInactive
	}
	if p.Deleting || p.Phase == PhaseSucceeded || p.Phase == PhaseFailed {
		return false, ExemptInactive
	}
	if p.Static {
		return false, ExemptStatic
	}
	if p.Critical || p.Priority >= SystemClusterCriticalPriority {
		return false, ExemptCritical
	}
	return true, ExemptNone
}

// ExemptPod pairs a pod with the reason it was excluded from eviction.
type ExemptPod struct {
	Pod    *Pod
	Reason ExemptionReason
}

// SplitCandidates partitions pods into eviction candidates and exempt/inactive
// pods. The candidate slice preserves the input order; rankers reorder it.
func SplitCandidates(pods []*Pod) (candidates []*Pod, exempt []ExemptPod) {
	for _, pod := range pods {
		eligible, reason := pod.EvictionEligible()
		if eligible {
			candidates = append(candidates, pod)
		} else {
			exempt = append(exempt, ExemptPod{Pod: pod, Reason: reason})
		}
	}
	return candidates, exempt
}

// podIdentity is the final deterministic tie-breaker for total ordering.
func podIdentity(a, b *Pod) bool {
	if a.UID != b.UID {
		return a.UID < b.UID
	}
	if a.Namespace != b.Namespace {
		return a.Namespace < b.Namespace
	}
	if a.Name != b.Name {
		return a.Name < b.Name
	}
	return false
}
