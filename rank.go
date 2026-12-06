package eviction

import "sort"

// RankedPod is a pod annotated with its aggregated metrics and its 0-based
// position in the eviction order (rank 0 is the first pod to evict).
type RankedPod struct {
	Pod                  *Pod
	Metrics              PodMetrics
	Rank                 int
	ExceedsMemoryRequest bool
}

// RankResult is the output of a ranking pass: Candidates are ordered from
// first-to-evict to last; Exempt lists static/critical/inactive pods that were
// filtered out.
type RankResult struct {
	Signal     Signal
	Candidates []*RankedPod
	Exempt     []ExemptPod
}

// RankPods ranks the eviction-eligible pods for the given signal using the
// Kubelet Eviction Manager ordering rules. Exempt and inactive pods are
// excluded from the returned candidates but reported in RankResult.Exempt by
// RankResultFor. The input slice is never mutated.
func RankPods(signal Signal, pods []*Pod) []*RankedPod {
	return RankResultFor(signal, pods).Candidates
}

// RankResultFor runs the ranker and returns both ordered candidates and the
// exempt pods with reasons.
func RankResultFor(signal Signal, pods []*Pod) RankResult {
	candidates, exempt := SplitCandidates(pods)
	ranked := make([]*RankedPod, 0, len(candidates))
	for _, pod := range candidates {
		metrics := pod.Metrics()
		ranked = append(ranked, &RankedPod{
			Pod:                  pod,
			Metrics:              metrics,
			ExceedsMemoryRequest: metrics.MemoryUsage > metrics.MemoryRequest,
		})
	}

	switch signal {
	case SignalMemoryAvailable:
		sort.SliceStable(ranked, func(i, j int) bool { return lessMemory(ranked[i], ranked[j]) })
	case SignalNodeFSAvailable:
		sort.SliceStable(ranked, func(i, j int) bool {
			return lessByUsage(ranked[i], ranked[j], func(r *RankedPod) int64 { return r.Metrics.NodeFSUsage })
		})
	case SignalNodeFSInodesFree:
		sort.SliceStable(ranked, func(i, j int) bool {
			if ranked[i].Metrics.InodesUsed != ranked[j].Metrics.InodesUsed {
				return ranked[i].Metrics.InodesUsed > ranked[j].Metrics.InodesUsed
			}
			if ranked[i].Metrics.NodeFSUsage != ranked[j].Metrics.NodeFSUsage {
				return ranked[i].Metrics.NodeFSUsage > ranked[j].Metrics.NodeFSUsage
			}
			return podIdentity(ranked[i].Pod, ranked[j].Pod)
		})
	case SignalImageFSAvailable:
		sort.SliceStable(ranked, func(i, j int) bool {
			return lessByUsage(ranked[i], ranked[j], func(r *RankedPod) int64 { return r.Metrics.ImageFSUsage })
		})
	case SignalPIDAvailable:
		sort.SliceStable(ranked, func(i, j int) bool {
			return lessByUsage(ranked[i], ranked[j], func(r *RankedPod) int64 { return r.Metrics.PIDs })
		})
	default:
		// Unknown signal: preserve a deterministic identity order rather than
		// silently dropping pods.
		sort.SliceStable(ranked, func(i, j int) bool { return podIdentity(ranked[i].Pod, ranked[j].Pod) })
	}

	for index, item := range ranked {
		item.Rank = index
	}
	return RankResult{Signal: signal, Candidates: ranked, Exempt: exempt}
}

// lessMemory implements the Kubelet memory eviction comparator:
//  1. Pods whose memory usage strictly exceeds their memory request come
//     first (this is where request==0 BestEffort pods land whenever they use
//     any memory).
//  2. Lower Priority is evicted first.
//  3. Larger usage-above-request (MemoryExcess) is evicted first.
//  4. Larger raw memory usage, then pod identity, provide total determinism.
//
// QoS class is intentionally not a comparator key, exactly as in Kubelet: it
// is correlated with the request/exceedance structure above.
func lessMemory(a, b *RankedPod) bool {
	if a.ExceedsMemoryRequest != b.ExceedsMemoryRequest {
		return a.ExceedsMemoryRequest
	}
	if a.Pod.Priority != b.Pod.Priority {
		return a.Pod.Priority < b.Pod.Priority
	}
	if a.Metrics.MemoryExcess != b.Metrics.MemoryExcess {
		return a.Metrics.MemoryExcess > b.Metrics.MemoryExcess
	}
	if a.Metrics.MemoryUsage != b.Metrics.MemoryUsage {
		return a.Metrics.MemoryUsage > b.Metrics.MemoryUsage
	}
	return podIdentity(a.Pod, b.Pod)
}

// lessByUsage sorts by the signal's consumed resource descending and breaks
// exact ties by pod identity so the order is stable and reproducible.
func lessByUsage(a, b *RankedPod, usage func(*RankedPod) int64) bool {
	usageA := usage(a)
	usageB := usage(b)
	if usageA != usageB {
		return usageA > usageB
	}
	return podIdentity(a.Pod, b.Pod)
}

// EvictionOrder returns just the ordered pods for a signal.
func EvictionOrder(signal Signal, pods []*Pod) []*Pod {
	ranked := RankPods(signal, pods)
	order := make([]*Pod, 0, len(ranked))
	for _, item := range ranked {
		order = append(order, item.Pod)
	}
	return order
}

// ReclaimAmountFor returns the resource amount evicting the pod would release
// for the given signal, using the same metric the ranker sorts by.
func ReclaimAmountFor(signal Signal, metrics PodMetrics) int64 {
	switch signal {
	case SignalMemoryAvailable:
		return metrics.MemoryUsage
	case SignalNodeFSAvailable:
		return metrics.NodeFSUsage
	case SignalNodeFSInodesFree:
		return metrics.InodesUsed
	case SignalImageFSAvailable:
		return metrics.ImageFSUsage
	case SignalPIDAvailable:
		return metrics.PIDs
	default:
		return 0
	}
}

// GracePeriodSeconds implements the Kubelet grace-period rule: hard
// evictions terminate immediately (0s); soft evictions use
// min(podGracePeriod, maxPodGracePeriod), where a non-positive max means the
// cap is disabled (Kubelet default evictionMaxPodGracePeriod=0).
func GracePeriodSeconds(podGracePeriodSeconds, maxPodGracePeriodSeconds int64, trigger TriggerKind) int64 {
	switch trigger {
	case TriggerHard:
		return 0
	case TriggerSoft:
		if maxPodGracePeriodSeconds > 0 && podGracePeriodSeconds > maxPodGracePeriodSeconds {
			return maxPodGracePeriodSeconds
		}
		if podGracePeriodSeconds < 0 {
			return 0
		}
		return podGracePeriodSeconds
	default:
		return podGracePeriodSeconds
	}
}
