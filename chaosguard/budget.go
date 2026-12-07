package chaosguard

import (
	"errors"
	"fmt"
	"sort"
	"sync"
)

// Policy is the hard upper-bound admission policy. Every field is enforced as
// a strict limit; a zero value therefore denies any non-empty blast radius.
type Policy struct {
	MaxInstanceRatio float64
	MaxCrossAZs      int
	MaxTrafficRatio  float64
}

// Sentinel errors supporting errors.Is classification.
var (
	ErrBudgetExceeded  = errors.New("chaosguard: safety budget exceeded")
	ErrProtectedTarget = errors.New("chaosguard: protected core target")
	ErrUnknownPlan     = errors.New("chaosguard: unknown plan id")
	ErrDuplicatePlan   = errors.New("chaosguard: duplicate plan id")
	ErrEmptyTargetSet  = errors.New("chaosguard: plan target set is empty")
)

// AdmissionError explains why a plan was rejected. Unwrap returns the
// matching sentinel so callers can classify the rejection.
type AdmissionError struct {
	Op           string
	PlanID       string
	Reasons      []string
	ProtectedHit []ProtectedHit
	Cause        error
}

func (e *AdmissionError) Error() string {
	return fmt.Sprintf("chaosguard: admission %q for plan %q rejected: %v", e.Op, e.PlanID, e.Reasons)
}

func (e *AdmissionError) Unwrap() error { return e.Cause }

// Budget serializes concurrent drill admissions against a shared global
// safety budget. Each accepted plan is stored and the union of every active
// plan is re-evaluated on every submission.
type Budget struct {
	mu        sync.Mutex
	topology  *Topology
	plan      Policy
	global    Policy
	protected []ProtectedEntity
	plans     map[string][]Target
	order     []string
}

// NewBudget builds an admission controller. globalPolicy bounds the union of
// all concurrently admitted plans; planPolicy bounds each individual plan.
func NewBudget(topology *Topology, planPolicy, globalPolicy Policy, protected []ProtectedEntity) *Budget {
	copied := make([]ProtectedEntity, len(protected))
	copy(copied, protected)
	return &Budget{
		topology:  topology,
		plan:      planPolicy,
		global:    globalPolicy,
		protected: copied,
		plans:     make(map[string][]Target),
	}
}

type admittedPlan struct {
	id      string
	targets []Target
}

// AdmissionResult is returned for a successfully admitted plan.
type AdmissionResult struct {
	PlanID       string
	PlanRadius   BlastRadius
	UnionRadius  BlastRadius
	ActivePlanID []string
}

// Submit atomically validates a plan. On rejection no state is mutated and an
// *AdmissionError is returned.
func (b *Budget) Submit(planID string, targets []Target) (AdmissionResult, error) {
	b.mu.Lock()
	defer b.mu.Unlock()

	if planID == "" {
		return AdmissionResult{}, &AdmissionError{Op: "submit", PlanID: planID, Cause: ErrUnknownPlan, Reasons: []string{"plan id must not be empty"}}
	}
	if _, exists := b.plans[planID]; exists {
		return AdmissionResult{}, &AdmissionError{Op: "submit", PlanID: planID, Cause: ErrDuplicatePlan, Reasons: []string{"plan id already admitted"}}
	}
	if len(targets) == 0 {
		return AdmissionResult{}, &AdmissionError{Op: "submit", PlanID: planID, Cause: ErrEmptyTargetSet, Reasons: []string{"at least one target is required"}}
	}

	hits, err := b.topology.CheckProtected(targets, b.protected)
	if err != nil {
		return AdmissionResult{}, &AdmissionError{Op: "submit", PlanID: planID, Cause: err, Reasons: []string{err.Error()}}
	}
	if len(hits) > 0 {
		reasons := make([]string, 0, len(hits))
		for _, hit := range hits {
			reasons = append(reasons, "protected target: "+hit.Reason)
		}
		return AdmissionResult{}, &AdmissionError{Op: "submit", PlanID: planID, Cause: ErrProtectedTarget, Reasons: reasons, ProtectedHit: hits}
	}

	planRadius, err := b.topology.BlastRadius(targets)
	if err != nil {
		return AdmissionResult{}, &AdmissionError{Op: "submit", PlanID: planID, Cause: err, Reasons: []string{err.Error()}}
	}
	if reasons := checkPolicy("plan", b.plan, planRadius); len(reasons) > 0 {
		return AdmissionResult{}, &AdmissionError{Op: "submit", PlanID: planID, Cause: ErrBudgetExceeded, Reasons: reasons}
	}

	unionTargets := b.unionTargetsLocked(admittedPlan{id: planID, targets: targets})
	unionRadius, err := b.topology.BlastRadius(unionTargets)
	if err != nil {
		return AdmissionResult{}, &AdmissionError{Op: "submit", PlanID: planID, Cause: err, Reasons: []string{err.Error()}}
	}
	if reasons := checkPolicy("global union", b.global, unionRadius); len(reasons) > 0 {
		return AdmissionResult{}, &AdmissionError{Op: "submit", PlanID: planID, Cause: ErrBudgetExceeded, Reasons: reasons}
	}

	stored := make([]Target, len(targets))
	copy(stored, targets)
	b.plans[planID] = stored
	b.order = append(b.order, planID)

	active := make([]string, len(b.order))
	copy(active, b.order)
	return AdmissionResult{
		PlanID:       planID,
		PlanRadius:   planRadius,
		UnionRadius:  unionRadius,
		ActivePlanID: active,
	}, nil
}

// Release removes a finished plan so its budget contribution is returned.
func (b *Budget) Release(planID string) error {
	b.mu.Lock()
	defer b.mu.Unlock()
	if _, ok := b.plans[planID]; !ok {
		return fmt.Errorf("%w: %q", ErrUnknownPlan, planID)
	}
	delete(b.plans, planID)
	for i, id := range b.order {
		if id == planID {
			b.order = append(b.order[:i], b.order[i+1:]...)
			break
		}
	}
	return nil
}

// ActivePlans returns admitted plan identifiers in admission order.
func (b *Budget) ActivePlans() []string {
	b.mu.Lock()
	defer b.mu.Unlock()
	out := make([]string, len(b.order))
	copy(out, b.order)
	return out
}

// UnionBlastRadius reports the current combined impact surface of all active
// plans. An empty budget yields a zero-value radius.
func (b *Budget) UnionBlastRadius() (BlastRadius, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	targets := b.unionTargetsLocked()
	if len(targets) == 0 {
		return BlastRadius{TotalInstances: b.topology.TotalInstances()}, nil
	}
	return b.topology.BlastRadius(targets)
}

func (b *Budget) unionTargetsLocked(extra ...admittedPlan) []Target {
	seen := make(map[Target]bool)
	var union []Target
	add := func(targets []Target) {
		for _, target := range targets {
			if !seen[target] {
				seen[target] = true
				union = append(union, target)
			}
		}
	}
	for _, id := range b.order {
		add(b.plans[id])
	}
	for _, plan := range extra {
		add(plan.targets)
	}
	sort.SliceStable(union, func(i, j int) bool {
		a, c := union[i], union[j]
		if a.Kind != c.Kind {
			return a.Kind < c.Kind
		}
		if a.NodeID != c.NodeID {
			return a.NodeID < c.NodeID
		}
		if a.EdgeTo != c.EdgeTo {
			return a.EdgeTo < c.EdgeTo
		}
		return a.EdgeID < c.EdgeID
	})
	return union
}

func checkPolicy(scope string, policy Policy, radius BlastRadius) []string {
	var reasons []string
	if radius.InstanceRatio > policy.MaxInstanceRatio+epsilon {
		reasons = append(reasons, fmt.Sprintf(
			"%s instance ratio %.4f exceeds limit %.4f", scope, radius.InstanceRatio, policy.MaxInstanceRatio))
	}
	if radius.CrossAZCount > policy.MaxCrossAZs {
		reasons = append(reasons, fmt.Sprintf(
			"%s cross-AZ count %d exceeds limit %d", scope, radius.CrossAZCount, policy.MaxCrossAZs))
	}
	if radius.TrafficRatio > policy.MaxTrafficRatio+epsilon {
		reasons = append(reasons, fmt.Sprintf(
			"%s traffic ratio %.4f exceeds limit %.4f", scope, radius.TrafficRatio, policy.MaxTrafficRatio))
	}
	return reasons
}
