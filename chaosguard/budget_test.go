package chaosguard_test

import (
	"errors"
	"reflect"
	"testing"

	"prescreen.local/ps-7b5173ea85/chaosguard"
)

func testPolicies() (chaosguard.Policy, chaosguard.Policy) {
	plan := chaosguard.Policy{
		MaxInstanceRatio: 0.85,
		MaxCrossAZs:      3,
		MaxTrafficRatio:  0.65,
	}
	global := chaosguard.Policy{
		MaxInstanceRatio: 0.80,
		MaxCrossAZs:      3,
		MaxTrafficRatio:  0.58,
	}
	return plan, global
}

func TestBudgetUnionConflictRejectsSecondPlan(t *testing.T) {
	topology := newTestTopology(t)
	planPolicy, globalPolicy := testPolicies()
	budget := chaosguard.NewBudget(topology, planPolicy, globalPolicy, nil)

	planA := []chaosguard.Target{{Kind: chaosguard.TargetNode, NodeID: "inventory"}}
	planB := []chaosguard.Target{{Kind: chaosguard.TargetNode, NodeID: "payment"}}

	admittedA, err := budget.Submit("plan-a", planA)
	if err != nil {
		t.Fatalf("plan A admission: %v", err)
	}
	if !reflect.DeepEqual(admittedA.ActivePlanID, []string{"plan-a"}) {
		t.Fatalf("active plans = %v", admittedA.ActivePlanID)
	}
	if !approxEqual(admittedA.PlanRadius.InstanceRatio, 22.0/30.0) {
		t.Fatalf("plan A ratio = %v", admittedA.PlanRadius.InstanceRatio)
	}

	_, err = budget.Submit("plan-b", planB)
	if err == nil {
		t.Fatal("plan B must be rejected against union budget")
	}
	var admissionErr *chaosguard.AdmissionError
	if !errors.As(err, &admissionErr) {
		t.Fatalf("error type = %T, want *AdmissionError", err)
	}
	if !errors.Is(err, chaosguard.ErrBudgetExceeded) {
		t.Fatalf("error = %v, want ErrBudgetExceeded", err)
	}
	if len(admissionErr.Reasons) != 2 {
		t.Fatalf("reasons = %v, want both instance and traffic union violations", admissionErr.Reasons)
	}

	// Rejected submission must not consume any budget.
	if !reflect.DeepEqual(budget.ActivePlans(), []string{"plan-a"}) {
		t.Fatalf("active plans after rejection = %v", budget.ActivePlans())
	}

	union, err := budget.UnionBlastRadius()
	if err != nil {
		t.Fatalf("UnionBlastRadius: %v", err)
	}
	if !reflect.DeepEqual(union.AffectedNodes, []string{"api", "gw", "inventory", "order"}) {
		t.Fatalf("union must exclude rejected plan B, got %v", union.AffectedNodes)
	}

	if err := budget.Release("plan-a"); err != nil {
		t.Fatalf("Release: %v", err)
	}
	if len(budget.ActivePlans()) != 0 {
		t.Fatalf("budget should be empty after release, got %v", budget.ActivePlans())
	}

	admittedB, err := budget.Submit("plan-b", planB)
	if err != nil {
		t.Fatalf("plan B after release: %v", err)
	}
	if admittedB.UnionRadius.CrossAZCount != 3 {
		t.Fatalf("plan B cross AZ = %d, want 3", admittedB.UnionRadius.CrossAZCount)
	}
}

func TestBudgetRejectsProtectedAndDuplicate(t *testing.T) {
	topology := newTestTopology(t)
	planPolicy, globalPolicy := testPolicies()
	protected := []chaosguard.ProtectedEntity{
		{Kind: chaosguard.TargetNode, NodeID: "ledger", Reason: "protected ledger"},
	}
	budget := chaosguard.NewBudget(topology, planPolicy, globalPolicy, protected)

	_, err := budget.Submit("core-drill", []chaosguard.Target{
		{Kind: chaosguard.TargetNode, NodeID: "ledger"},
	})
	if !errors.Is(err, chaosguard.ErrProtectedTarget) {
		t.Fatalf("protected error = %v", err)
	}
	var admissionErr *chaosguard.AdmissionError
	if !errors.As(err, &admissionErr) || len(admissionErr.ProtectedHit) != 1 {
		t.Fatalf("protected hits missing from error: %v", err)
	}

	targets := []chaosguard.Target{{Kind: chaosguard.TargetNode, NodeID: "inventory"}}
	if _, err := budget.Submit("dup", targets); err != nil {
		t.Fatalf("first submit: %v", err)
	}
	if _, err := budget.Submit("dup", targets); !errors.Is(err, chaosguard.ErrDuplicatePlan) {
		t.Fatalf("duplicate error = %v", err)
	}
	if _, err := budget.Submit("empty", nil); !errors.Is(err, chaosguard.ErrEmptyTargetSet) {
		t.Fatalf("empty target error = %v", err)
	}
	if err := budget.Release("missing"); !errors.Is(err, chaosguard.ErrUnknownPlan) {
		t.Fatalf("unknown release error = %v", err)
	}
}

func TestBudgetPerPlanLimitEnforcedBeforeUnion(t *testing.T) {
	topology := newTestTopology(t)
	strictPlan := chaosguard.Policy{
		MaxInstanceRatio: 0.1,
		MaxCrossAZs:      1,
		MaxTrafficRatio:  0.1,
	}
	looseGlobal := chaosguard.Policy{
		MaxInstanceRatio: 1,
		MaxCrossAZs:      3,
		MaxTrafficRatio:  1,
	}
	budget := chaosguard.NewBudget(topology, strictPlan, looseGlobal, nil)

	_, err := budget.Submit("too-large", []chaosguard.Target{
		{Kind: chaosguard.TargetNode, NodeID: "inventory"},
	})
	if !errors.Is(err, chaosguard.ErrBudgetExceeded) {
		t.Fatalf("per-plan limit error = %v", err)
	}
	var admissionErr *chaosguard.AdmissionError
	if !errors.As(err, &admissionErr) {
		t.Fatalf("admission error type = %T", err)
	}
	for _, reason := range admissionErr.Reasons {
		if reason == "" || reason[:4] != "plan" {
			t.Fatalf("expected plan-scoped reason, got %q", reason)
		}
	}
}

func TestEmptyBudgetUnionAndAdmissionOrder(t *testing.T) {
	topology := newTestTopology(t)
	planPolicy, globalPolicy := testPolicies()
	budget := chaosguard.NewBudget(topology, planPolicy, globalPolicy, nil)

	empty, err := budget.UnionBlastRadius()
	if err != nil {
		t.Fatalf("empty union: %v", err)
	}
	if empty.TotalInstances != topology.TotalInstances() || len(empty.AffectedNodes) != 0 {
		t.Fatalf("empty union radius = %+v", empty)
	}

	if _, err := budget.Submit("", []chaosguard.Target{
		{Kind: chaosguard.TargetNode, NodeID: "gw"},
	}); !errors.Is(err, chaosguard.ErrUnknownPlan) {
		t.Fatalf("empty plan id error = %v", err)
	}

	if _, err := budget.Submit("one", []chaosguard.Target{
		{Kind: chaosguard.TargetNode, NodeID: "inventory"},
	}); err != nil {
		t.Fatalf("submit one: %v", err)
	}
	if _, err := budget.Submit("two", []chaosguard.Target{
		{Kind: chaosguard.TargetNode, NodeID: "inventory"},
	}); err != nil {
		t.Fatalf("identical target under a second plan should still admit: %v", err)
	}
	if got := budget.ActivePlans(); !reflect.DeepEqual(got, []string{"one", "two"}) {
		t.Fatalf("admission order = %v", got)
	}
	if err := budget.Release("one"); err != nil {
		t.Fatalf("release one: %v", err)
	}
	if got := budget.ActivePlans(); !reflect.DeepEqual(got, []string{"two"}) {
		t.Fatalf("order after release = %v", got)
	}
}
