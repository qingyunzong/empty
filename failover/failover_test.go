package failover

import (
	"context"
	"net/netip"
	"testing"
	"time"
)

func mustAddr(t *testing.T, s string) netip.Addr {
	t.Helper()
	a, err := netip.ParseAddr(s)
	if err != nil {
		t.Fatalf("addr %q: %v", s, err)
	}
	return a
}

func mustPrefix(t *testing.T, cidr string) netip.Prefix {
	t.Helper()
	p, err := netip.ParsePrefix(cidr)
	if err != nil {
		t.Fatalf("prefix %q: %v", cidr, err)
	}
	return p
}

func newPair(t *testing.T, mclt time.Duration) (*HAPair, *ManualClock) {
	t.Helper()
	start := time.Date(2026, 12, 6, 8, 0, 0, 0, time.UTC)
	clock := NewManualClock(start)
	pair := NewHAPair("dc", mclt,
		NewMemoryStore(), NewMemoryStore(), clock, 128)
	t.Cleanup(func() { _ = pair.Close() })

	subnet := mustPrefix(t, "10.9.0.0/24")
	SplitPool(pair.Primary.Store(), subnet,
		mustAddr(t, "10.9.0.10"), mustAddr(t, "10.9.0.19"),
		RolePrimary, start)
	SplitPool(pair.Secondary.Store(), subnet,
		mustAddr(t, "10.9.0.10"), mustAddr(t, "10.9.0.19"),
		RoleSecondary, start)
	return pair, clock
}

// TestSplitPoolNoCollision exhausts both peers and proves the deterministic
// split gives disjoint allocations across the full pool.
func TestSplitPoolNoCollision(t *testing.T) {
	pair, clock := newPair(t, 30*time.Second)

	allocated := make(map[netip.Addr]Role)
	grab := func(peer *Peer, role Role) {
		peer.Store().Range(func(lease Lease) bool {
			if lease.State != StateFree || lease.Owner != role {
				return true
			}
			if !peer.CanAllocate(lease) {
				t.Fatalf("locally owned FREE %v must be allocatable", lease.IP)
			}
			if owner, dup := allocated[lease.IP]; dup {
				t.Fatalf("IP %v allocated by both %v and %v", lease.IP, owner, role)
			}
			allocated[lease.IP] = role
			lease.State = StateAllocated
			lease.ClientID = role.String()
			lease.IAStartTime = clock.Now()
			lease.IAExpire = clock.Now().Add(time.Minute)
			peer.Store().Put(lease)
			return true
		})
	}
	grab(pair.Primary, RolePrimary)
	grab(pair.Secondary, RoleSecondary)

	if len(allocated) != 10 {
		t.Fatalf("allocated %d addresses, want all 10 pool addresses", len(allocated))
	}

	// Backup slices must never be allocatable while NORMAL.
	pair.Primary.Store().Range(func(lease Lease) bool {
		if lease.State == StateBackup && pair.Primary.CanAllocate(lease) {
			t.Fatalf("BACKUP %v allocatable in NORMAL", lease.IP)
		}
		return true
	})

	// Initial lead time is MCLT-clamped; a BNDACK-confirmed renewal gets full TTL.
	clamped := pair.Primary.GrantTTL(time.Hour, false)
	if clamped != 30*time.Second {
		t.Fatalf("unbound grant = %v, want MCLT", clamped)
	}
	full := pair.Primary.GrantTTL(time.Hour, true)
	if full != time.Hour {
		t.Fatalf("bound renewal = %v, want full requested TTL", full)
	}
}

// TestPartnerDownMCLTWindow verifies the partner BACKUP slice and expired
// leases remain locked for the full MCLT safety window after PARTNER-DOWN.
func TestPartnerDownMCLTWindow(t *testing.T) {
	pair, clock := newPair(t, 30*time.Second)
	survivor := pair.Primary

	if err := survivor.EnterPartnerDown(); err == nil {
		t.Fatalf("PARTNER-DOWN must be rejected from NORMAL")
	}
	if err := survivor.ContactLost(); err != nil {
		t.Fatalf("contact lost: %v", err)
	}
	if survivor.State() != StateCommInterrupted {
		t.Fatalf("state = %v", survivor.State())
	}

	// During COMM-INT the partner slice remains locked.
	var backup Lease
	survivor.Store().Range(func(lease Lease) bool {
		if lease.State == StateBackup {
			backup = lease
			return false
		}
		return true
	})
	if survivor.CanAllocate(backup) {
		t.Fatalf("BACKUP allocatable during COMMUNICATIONS-INTERRUPTED")
	}

	if err := survivor.EnterPartnerDown(); err != nil {
		t.Fatalf("enter partner down: %v", err)
	}

	// Just before MCLT elapses, takeover is still forbidden.
	clock.Advance(29 * time.Second)
	if survivor.CanAllocate(backup) {
		t.Fatalf("BACKUP allocatable before MCLT elapsed")
	}
	if survivor.PartnerDownElapsed() >= survivor.MCLT() {
		t.Fatalf("MCLT window unexpectedly elapsed")
	}

	// Simulate an expired partner lease; it too stays locked until the window.
	expiredIP := mustAddr(t, "10.9.0.18")
	expired := Lease{
		IP:       expiredIP,
		State:    StateExpired,
		Owner:    RoleSecondary,
		Subnet:   mustPrefix(t, "10.9.0.0/24"),
		IAExpire: clock.Now().Add(-time.Second),
	}
	survivor.Store().Put(expired)
	if survivor.CanAllocate(expired) {
		t.Fatalf("expired partner lease reused before MCLT window")
	}

	// At and after MCLT, takeover becomes safe.
	clock.Advance(time.Second)
	if !survivor.CanAllocate(backup) {
		t.Fatalf("BACKUP still locked once MCLT elapsed")
	}
	if !survivor.CanAllocate(expired) {
		t.Fatalf("expired partner lease still locked once MCLT elapsed")
	}

	// Local FREE addresses remain available throughout the outage.
	var localFree Lease
	survivor.Store().Range(func(lease Lease) bool {
		if lease.State == StateFree && lease.Owner == RolePrimary {
			localFree = lease
			return false
		}
		return true
	})
	if !survivor.CanAllocate(localFree) {
		t.Fatalf("local FREE must remain allocatable during PARTNER-DOWN")
	}
}

func TestStateTransitions(t *testing.T) {
	pair, _ := newPair(t, 5*time.Second)
	p := pair.Primary

	if err := p.RecoveryComplete(); err == nil {
		t.Fatalf("RECOVER-WAIT only legal from RECOVER")
	}
	if err := p.FinishRecoverWait(); err == nil {
		t.Fatalf("NORMAL only legal from RECOVER-WAIT")
	}
	if err := p.BeginRecovery(); err != nil {
		t.Fatalf("NORMAL -> RECOVER: %v", err)
	}
	if err := p.ContactLost(); err == nil {
		t.Fatalf("COMM-INT not legal from RECOVER")
	}
	if err := p.RecoveryComplete(); err != nil {
		t.Fatalf("RECOVER -> RECOVER-WAIT: %v", err)
	}
	if err := p.FinishRecoverWait(); err != nil {
		t.Fatalf("RECOVER-WAIT -> NORMAL: %v", err)
	}
	if p.State() != StateNormal {
		t.Fatalf("final state = %v", p.State())
	}

	// Reconnected partner path.
	if err := p.ContactLost(); err != nil {
		t.Fatalf("contact lost: %v", err)
	}
	if err := p.EnterPartnerDown(); err != nil {
		t.Fatalf("partner down: %v", err)
	}
	if err := p.BeginRecovery(); err != nil {
		t.Fatalf("PARTNER-DOWN -> RECOVER: %v", err)
	}
	if err := p.RecoveryComplete(); err != nil {
		t.Fatalf("recovery: %v", err)
	}
	if err := p.FinishRecoverWait(); err != nil {
		t.Fatalf("finish: %v", err)
	}
}

func TestBNDUPDRoundTrip(t *testing.T) {
	pair, clock := newPair(t, 10*time.Second)
	info := LeaseInfo{
		IP:       mustAddr(t, "10.9.0.11"),
		ClientID: "client-1",
		State:    StateAllocated,
		Subnet:   mustPrefix(t, "10.9.0.0/24"),
		Start:    clock.Now(),
		Expire:   clock.Now().Add(10 * time.Second),
		Bound:    true,
	}
	if err := pair.Primary.SendBindingUpdate(info); err != nil {
		t.Fatalf("BNDUPD: %v", err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	if err := pair.Primary.WaitIdle(ctx); err != nil {
		t.Fatalf("wait BNDACK: %v", err)
	}
	got, ok := pair.Secondary.Store().Get(info.IP)
	if !ok || got.ClientID != "client-1" || got.State != StateAllocated || !got.Bound {
		t.Fatalf("partner store mismatch: %+v ok=%v", got, ok)
	}
	if pair.Primary.InFlight() != 0 {
		t.Fatalf("in-flight counter not cleared")
	}
}

func TestAbandonedNeverAllocatable(t *testing.T) {
	pair, clock := newPair(t, 10*time.Second)
	lease := Lease{
		IP:       mustAddr(t, "10.9.0.10"),
		State:    StateAbandoned,
		Owner:    RolePrimary,
		Subnet:   mustPrefix(t, "10.9.0.0/24"),
		IAExpire: clock.Now(),
	}
	pair.Primary.Store().Put(lease)
	if pair.Primary.CanAllocate(lease) {
		t.Fatalf("ABANDONED lease must never be allocatable")
	}
}

// TestRecoverReclaimsExpiredPartnerLease covers the post-outage reconciliation
// path: RECOVER may reclaim expired partner leases, RECOVER-WAIT may not.
func TestRecoverReclaimsExpiredPartnerLease(t *testing.T) {
	pair, clock := newPair(t, 10*time.Second)
	p := pair.Primary

	expired := Lease{
		IP:       mustAddr(t, "10.9.0.17"),
		State:    StateExpired,
		Owner:    RoleSecondary,
		Subnet:   mustPrefix(t, "10.9.0.0/24"),
		IAExpire: clock.Now().Add(-time.Second),
	}
	if p.CanAllocate(expired) {
		t.Fatalf("partner expired lease must be locked in NORMAL")
	}
	if err := p.BeginRecovery(); err != nil {
		t.Fatalf("begin recovery: %v", err)
	}
	if !p.CanAllocate(expired) {
		t.Fatalf("expired partner lease must be reclaimable in RECOVER")
	}
	if err := p.RecoveryComplete(); err != nil {
		t.Fatalf("recovery complete: %v", err)
	}
	// RECOVER-WAIT is a draining state: no new takeovers until NORMAL.
	if p.CanAllocate(expired) {
		t.Fatalf("no allocation allowed while in RECOVER-WAIT")
	}
	if err := p.FinishRecoverWait(); err != nil {
		t.Fatalf("finish recover wait: %v", err)
	}
	if p.State() != StateNormal {
		t.Fatalf("state = %v", p.State())
	}
}
