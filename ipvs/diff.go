package ipvs

import (
	"fmt"
	"sort"
	"time"
)

// OpKind identifies a reconcile instruction. Declaration order defines
// the application order: VSes are created/updated before their RSes,
// RSes are removed before their VSes.
type OpKind int

const (
	OpAddVS OpKind = iota
	OpUpdateVS
	OpAddRS
	OpUpdateRS
	OpDelRS
	OpDelVS
	OpAddMasq
	OpDelMasq
)

func (k OpKind) String() string {
	switch k {
	case OpAddVS:
		return "AddVS"
	case OpUpdateVS:
		return "UpdateVS"
	case OpAddRS:
		return "AddRS"
	case OpUpdateRS:
		return "UpdateRS"
	case OpDelRS:
		return "DelRS"
	case OpDelVS:
		return "DelVS"
	case OpAddMasq:
		return "AddMasq"
	case OpDelMasq:
		return "DelMasq"
	}
	return "Unknown"
}

// Op is a single ordered reconcile instruction.
type Op struct {
	Kind   OpKind
	VS     *VirtualServer // set for AddVS/UpdateVS/DelVS
	RS     *RealServer    // set for AddRS/UpdateRS/DelRS
	CIDR   string         // set for AddMasq/DelMasq
	Reason string
}

func (o Op) String() string {
	target := o.CIDR
	if o.VS != nil {
		target = o.VS.Key.String()
	}
	if o.RS != nil {
		target = o.RS.Key.String()
	}
	if o.Reason != "" {
		return fmt.Sprintf("%s %s (%s)", o.Kind, target, o.Reason)
	}
	return fmt.Sprintf("%s %s", o.Kind, target)
}

// Diff computes the minimal ordered instruction set that transforms
// current into desired.
//
// Graceful termination: a real server that disappears from the desired
// state (or is published as Terminating with weight 0) is never deleted
// while it still has active connections and its termination grace
// period has not elapsed. Instead its weight is driven to 0 so it only
// serves established flows. It is deleted once ActiveConns reaches 0
// or the grace period expires.
func Diff(desired, current *Table, now time.Time, gracePeriod time.Duration) []Op {
	var ops []Op

	for _, key := range sortedVSKeys(desired.VirtualServers) {
		d := desired.VirtualServers[key]
		c, ok := current.VirtualServers[key]
		if !ok {
			cp := *d
			ops = append(ops, Op{Kind: OpAddVS, VS: &cp})
		} else if !c.sameConfig(d) {
			cp := *d
			ops = append(ops, Op{Kind: OpUpdateVS, VS: &cp})
		}
	}

	for _, key := range sortedRSKeys(desired.RealServers) {
		d := desired.RealServers[key]
		c, ok := current.RealServers[key]
		if !ok {
			cp := *d
			if cp.Terminating && cp.TerminatingSince.IsZero() {
				cp.TerminatingSince = now
			}
			ops = append(ops, Op{Kind: OpAddRS, RS: &cp})
			continue
		}
		if !c.sameConfig(d) {
			cp := *d
			cp.ActiveConns = c.ActiveConns
			cp.InactiveConns = c.InactiveConns
			cp.TerminatingSince = c.TerminatingSince
			if cp.Terminating && !c.Terminating {
				cp.TerminatingSince = now
			}
			ops = append(ops, Op{Kind: OpUpdateRS, RS: &cp})
		}
	}

	for _, key := range sortedRSKeys(current.RealServers) {
		if _, ok := desired.RealServers[key]; ok {
			continue
		}
		c := current.RealServers[key]
		since := c.TerminatingSince
		if since.IsZero() {
			since = now
		}
		draining := c.ActiveConns > 0 && now.Before(since.Add(gracePeriod))
		if draining {
			if c.Weight != 0 || !c.Terminating {
				cp := *c
				cp.Weight = 0
				cp.Terminating = true
				cp.TerminatingSince = since
				ops = append(ops, Op{Kind: OpUpdateRS, RS: &cp, Reason: "graceful-termination"})
			}
			continue
		}
		reason := "removed"
		if c.ActiveConns > 0 {
			reason = "grace-period-expired"
		}
		ops = append(ops, Op{Kind: OpDelRS, RS: c, Reason: reason})
	}

	for _, key := range sortedVSKeys(current.VirtualServers) {
		if _, ok := desired.VirtualServers[key]; !ok {
			ops = append(ops, Op{Kind: OpDelVS, VS: current.VirtualServers[key]})
		}
	}

	for _, cidr := range sortedStrings(keysOf(desired.MasqueradeCIDRs)) {
		if !current.MasqueradeCIDRs[cidr] {
			ops = append(ops, Op{Kind: OpAddMasq, CIDR: cidr})
		}
	}
	for _, cidr := range sortedStrings(keysOf(current.MasqueradeCIDRs)) {
		if !desired.MasqueradeCIDRs[cidr] {
			ops = append(ops, Op{Kind: OpDelMasq, CIDR: cidr})
		}
	}

	sort.SliceStable(ops, func(i, j int) bool {
		if ops[i].Kind != ops[j].Kind {
			return ops[i].Kind < ops[j].Kind
		}
		return opSortKey(ops[i]) < opSortKey(ops[j])
	})
	return ops
}

// Apply mutates t by executing ops in order. Data-plane counters on
// real servers are preserved across updates.
func Apply(t *Table, ops []Op) {
	for _, op := range ops {
		switch op.Kind {
		case OpAddVS, OpUpdateVS:
			cp := *op.VS
			t.VirtualServers[op.VS.Key] = &cp
		case OpAddRS, OpUpdateRS:
			cp := *op.RS
			if old, ok := t.RealServers[op.RS.Key]; ok {
				cp.ActiveConns = old.ActiveConns
				cp.InactiveConns = old.InactiveConns
			}
			t.RealServers[op.RS.Key] = &cp
		case OpDelRS:
			delete(t.RealServers, op.RS.Key)
		case OpDelVS:
			delete(t.VirtualServers, op.VS.Key)
		case OpAddMasq:
			t.MasqueradeCIDRs[op.CIDR] = true
		case OpDelMasq:
			delete(t.MasqueradeCIDRs, op.CIDR)
		}
	}
}

func opSortKey(o Op) string {
	switch {
	case o.RS != nil:
		return o.RS.Key.String()
	case o.VS != nil:
		return o.VS.Key.String()
	default:
		return o.CIDR
	}
}

func sortedVSKeys(m map[VSKey]*VirtualServer) []VSKey {
	keys := make([]VSKey, 0, len(m))
	for k := range m {
		keys = append(keys, k)
	}
	sort.Slice(keys, func(i, j int) bool { return keys[i].String() < keys[j].String() })
	return keys
}

func sortedRSKeys(m map[RSKey]*RealServer) []RSKey {
	keys := make([]RSKey, 0, len(m))
	for k := range m {
		keys = append(keys, k)
	}
	sort.Slice(keys, func(i, j int) bool { return keys[i].String() < keys[j].String() })
	return keys
}

func keysOf(m map[string]bool) []string {
	keys := make([]string, 0, len(m))
	for k := range m {
		keys = append(keys, k)
	}
	return keys
}

func sortedStrings(s []string) []string {
	sort.Strings(s)
	return s
}
