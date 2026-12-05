package replication_test

import (
	"errors"
	"fmt"
	"reflect"
	"sync"
	"testing"

	"prescreen.local/ps-8c115a2a69/gtidset"
	"prescreen.local/ps-8c115a2a69/replication"
)

var (
	testUUIDA     = gtidset.MustParseUUID("11111111-1111-1111-1111-111111111111")
	testUUIDB     = gtidset.MustParseUUID("22222222-2222-2222-2222-222222222222")
	testLocalUUID = gtidset.MustParseUUID("44444444-4444-4444-4444-444444444444")
)

func testGTID(uuidValue gtidset.UUID, sequence int64) gtidset.GTID {
	return gtidset.GTID{UUID: uuidValue, Sequence: sequence}
}

func numberedTransactions(uuidValue gtidset.UUID, count int64) []replication.Transaction {
	transactions := make([]replication.Transaction, 0, int(count))
	for sequence := int64(1); sequence <= count; sequence++ {
		transactions = append(transactions, replication.Transaction{
			GTID:    testGTID(uuidValue, sequence),
			Payload: fmt.Sprintf("transaction-%s-%d", uuidValue.String()[:8], sequence),
		})
	}
	return transactions
}

func pendingSequences(plan *replication.ReplayPlan) []int64 {
	sequences := make([]int64, 0, len(plan.Pending))
	for _, item := range plan.Pending {
		sequences = append(sequences, item.GTID.Sequence)
	}
	return sequences
}

func snapshotSequences(snapshot replication.GapSnapshot) []int64 {
	sequences := make([]int64, 0, len(snapshot.InFlight))
	for _, gtid := range snapshot.InFlight {
		sequences = append(sequences, gtid.Sequence)
	}
	return sequences
}

func TestHandshakeFilePruningByPreviousGTIDs(t *testing.T) {
	master, err := replication.NewMasterFromTransactions(testUUIDA, numberedTransactions(testUUIDA, 8), 2)
	if err != nil {
		t.Fatalf("NewMasterFromTransactions failed: %v", err)
	}
	if len(master.Files) != 4 {
		t.Fatalf("len(Files) = %d, want 4", len(master.Files))
	}

	wantPrevious := []string{
		"",
		testUUIDA.String() + ":1-2",
		testUUIDA.String() + ":1-4",
		testUUIDA.String() + ":1-6",
	}
	for i, want := range wantPrevious {
		if got := master.Files[i].PreviousGTIDs.String(); got != want {
			t.Fatalf("file %d Previous_gtids = %q, want %q", i, got, want)
		}
		if header := master.Files[i].HeaderEvent(); header.Type != replication.EventPreviousGTIDs {
			t.Fatalf("file %d header type = %q", i, header.Type)
		}
	}

	executed := gtidset.MustParse(testUUIDA.String() + ":1-4")
	plan, err := master.Handshake(replication.HandshakeRequest{
		ReplicaUUID: testLocalUUID,
		Executed:    executed,
	})
	if err != nil {
		t.Fatalf("Handshake failed: %v", err)
	}

	if len(plan.SkippedFiles) != 2 {
		t.Fatalf("len(SkippedFiles) = %d, want 2: %+v", len(plan.SkippedFiles), plan.SkippedFiles)
	}
	wantSkipped := []string{"mysql-bin.000001", "mysql-bin.000002"}
	for i, wantName := range wantSkipped {
		if plan.SkippedFiles[i].Name != wantName {
			t.Fatalf("skipped file %d = %q, want %q", i, plan.SkippedFiles[i].Name, wantName)
		}
	}

	if plan.PruneStart.FileIndex != 2 || plan.PruneStart.FileName != "mysql-bin.000003" {
		t.Fatalf("PruneStart = %+v, want file index 2 mysql-bin.000003", plan.PruneStart)
	}
	if len(plan.BackwardTrace) != 4 {
		t.Fatalf("len(BackwardTrace) = %d, want 4", len(plan.BackwardTrace))
	}
	if plan.BackwardTrace[0].Index != 3 || plan.BackwardTrace[0].Name != "mysql-bin.000004" {
		t.Fatalf("reverse scan did not start at newest file: %+v", plan.BackwardTrace[0])
	}
	if plan.BackwardTrace[0].PreviousMissing.String() != testUUIDA.String()+":5-6" {
		t.Fatalf("newest header missing = %q", plan.BackwardTrace[0].PreviousMissing.String())
	}
	if !plan.BackwardTrace[1].Matched || plan.BackwardTrace[1].Index != 2 {
		t.Fatalf("boundary trace entry = %+v", plan.BackwardTrace[1])
	}

	wantReplaySet := testUUIDA.String() + ":5-8"
	if got := plan.ReplayGTIDs.String(); got != wantReplaySet {
		t.Fatalf("ReplayGTIDs = %q, want %q", got, wantReplaySet)
	}
	if wantSequences := []int64{5, 6, 7, 8}; !reflect.DeepEqual(pendingSequences(plan), wantSequences) {
		t.Fatalf("pending sequences = %v, want %v", pendingSequences(plan), wantSequences)
	}

	firstPendingPosition := master.Files[2].Events[0].Position
	if plan.ReplayStart == nil {
		t.Fatal("ReplayStart is nil")
	}
	if plan.ReplayStart.FileIndex != 2 || plan.ReplayStart.FileName != "mysql-bin.000003" || plan.ReplayStart.Position != firstPendingPosition {
		t.Fatalf("ReplayStart = %+v, want position %d in mysql-bin.000003", plan.ReplayStart, firstPendingPosition)
	}
	for _, item := range plan.Events {
		if item.Decision != replication.DecisionReplay {
			t.Fatalf("event %s unexpectedly decision %s", item.GTID.String(), item.Decision)
		}
	}
}

func TestHandshakeDetectsPurgedRequiredGTIDs(t *testing.T) {
	master, err := replication.NewMasterFromTransactions(testUUIDA, numberedTransactions(testUUIDA, 12), 3)
	if err != nil {
		t.Fatalf("NewMasterFromTransactions failed: %v", err)
	}
	if err := master.PurgeFilesBefore(2); err != nil {
		t.Fatalf("PurgeFilesBefore failed: %v", err)
	}
	if len(master.Files) != 2 {
		t.Fatalf("after purge len(Files) = %d, want 2", len(master.Files))
	}
	if got := master.PurgedGTIDs.String(); got != testUUIDA.String()+":1-6" {
		t.Fatalf("PurgedGTIDs = %q", got)
	}

	purgedCases := []struct {
		name        string
		executed    *gtidset.GtidSet
		wantMissing string
	}{
		{name: "empty executed", executed: gtidset.New(), wantMissing: testUUIDA.String() + ":1-6"},
		{name: "partial executed", executed: gtidset.MustParse(testUUIDA.String() + ":1-3"), wantMissing: testUUIDA.String() + ":4-6"},
	}
	for _, tc := range purgedCases {
		t.Run(tc.name, func(t *testing.T) {
			_, err := master.Handshake(replication.HandshakeRequest{
				ReplicaUUID: testLocalUUID,
				Executed:    tc.executed,
			})
			if !errors.Is(err, replication.ErrMasterHasPurgedRequiredGTIDs) {
				t.Fatalf("Handshake error = %v, want ErrMasterHasPurgedRequiredGTIDs", err)
			}
			var handshakeError *replication.HandshakeError
			if !errors.As(err, &handshakeError) {
				t.Fatalf("error %T is not *HandshakeError", err)
			}
			if handshakeError.Code != replication.CodeMasterHasPurgedRequiredGTIDs {
				t.Fatalf("code = %q", handshakeError.Code)
			}
			if got := handshakeError.Missing.String(); got != tc.wantMissing {
				t.Fatalf("missing purged set = %q, want %q", got, tc.wantMissing)
			}
		})
	}

	satisfied := gtidset.MustParse(testUUIDA.String() + ":1-6")
	plan, err := master.Handshake(replication.HandshakeRequest{
		ReplicaUUID: testLocalUUID,
		Executed:    satisfied,
	})
	if err != nil {
		t.Fatalf("satisfied purged handshake failed: %v", err)
	}
	if plan.PruneStart.FileName != "mysql-bin.000003" {
		t.Fatalf("PruneStart = %+v, want mysql-bin.000003", plan.PruneStart)
	}
	if got := plan.ReplayGTIDs.String(); got != testUUIDA.String()+":7-12" {
		t.Fatalf("ReplayGTIDs = %q, want %s:7-12", got, testUUIDA.String())
	}

	fullyCaughtUp := gtidset.MustParse(testUUIDA.String() + ":1-12")
	caughtUpPlan, err := master.Handshake(replication.HandshakeRequest{
		ReplicaUUID: testLocalUUID,
		Executed:    fullyCaughtUp,
	})
	if err != nil {
		t.Fatalf("fully caught-up handshake failed: %v", err)
	}
	if len(caughtUpPlan.Pending) != 0 {
		t.Fatalf("pending = %v, want no events", pendingSequences(caughtUpPlan))
	}
	if caughtUpPlan.PruneStart.FileIndex != 1 || caughtUpPlan.PruneStart.FileName != "mysql-bin.000004" {
		t.Fatalf("caught-up PruneStart = %+v", caughtUpPlan.PruneStart)
	}
	for _, item := range caughtUpPlan.Events {
		if item.Decision != replication.DecisionSkipExecuted {
			t.Fatalf("event %s decision = %s, want skip_executed", item.GTID.String(), item.Decision)
		}
	}
}

func TestMultiSourceFilteringAndLoopPrevention(t *testing.T) {
	transactions := []replication.Transaction{
		{GTID: testGTID(testUUIDA, 1), Payload: "source-a-1"},
		{GTID: testGTID(testUUIDA, 2), Payload: "source-a-2"},
		{GTID: testGTID(testUUIDB, 1), Payload: "source-b-1"},
		{GTID: testGTID(testUUIDB, 2), Payload: "source-b-2"},
		{GTID: testGTID(testLocalUUID, 1), Payload: "reflected-loop"},
	}
	master, err := replication.NewMasterFromTransactions(testUUIDA, transactions, 2)
	if err != nil {
		t.Fatalf("NewMasterFromTransactions failed: %v", err)
	}

	executed := gtidset.MustParse(testUUIDA.String() + ":1," + testUUIDB.String() + ":1")
	plan, err := master.Handshake(replication.HandshakeRequest{
		ReplicaUUID: testLocalUUID,
		Executed:    executed,
	})
	if err != nil {
		t.Fatalf("Handshake failed: %v", err)
	}

	decisions := make(map[replication.Decision]int)
	var loopEvent *replication.PlannedEvent
	for i := range plan.Events {
		item := &plan.Events[i]
		decisions[item.Decision]++
		if item.GTID.UUID == testLocalUUID {
			loopEvent = item
		}
	}
	if loopEvent == nil {
		t.Fatal("reflected local-UUID event was not present in plan")
	}
	if !loopEvent.Loopback || loopEvent.Decision != replication.DecisionSkipLoop {
		t.Fatalf("loop event classification = %+v", loopEvent)
	}
	if decisions[replication.DecisionReplay] != 2 {
		t.Fatalf("replay count = %d, want 2", decisions[replication.DecisionReplay])
	}
	if decisions[replication.DecisionSkipExecuted] != 2 {
		t.Fatalf("executed-skip count = %d, want 2", decisions[replication.DecisionSkipExecuted])
	}
	if decisions[replication.DecisionSkipLoop] != 1 {
		t.Fatalf("loop-skip count = %d, want 1", decisions[replication.DecisionSkipLoop])
	}
	wantReplay := testUUIDA.String() + ":2," + testUUIDB.String() + ":2"
	if got := plan.ReplayGTIDs.String(); got != wantReplay {
		t.Fatalf("ReplayGTIDs = %q, want %q", got, wantReplay)
	}
	wantMissing := testUUIDA.String() + ":2," + testUUIDB.String() + ":2," + testLocalUUID.String() + ":1"
	if got := plan.MissingGTIDs.String(); got != wantMissing {
		t.Fatalf("MissingGTIDs = %q, want %q", got, wantMissing)
	}
	for _, item := range plan.Pending {
		if item.GTID.UUID == testLocalUUID {
			t.Fatal("loopback event leaked into replay pending list")
		}
	}

	executedWithLoop := gtidset.MustParse(
		testUUIDA.String() + ":1," + testUUIDB.String() + ":1," + testLocalUUID.String() + ":1",
	)
	planWithLoopExecuted, err := master.Handshake(replication.HandshakeRequest{
		ReplicaUUID: testLocalUUID,
		Executed:    executedWithLoop,
	})
	if err != nil {
		t.Fatalf("second Handshake failed: %v", err)
	}
	var loopAgain *replication.PlannedEvent
	for i := range planWithLoopExecuted.Events {
		item := &planWithLoopExecuted.Events[i]
		if item.GTID.UUID == testLocalUUID {
			loopAgain = item
		}
	}
	if loopAgain == nil || !loopAgain.AlreadyExecuted || loopAgain.Decision != replication.DecisionSkipLoop {
		t.Fatalf("executed loop event should still be classified as loop: %+v", loopAgain)
	}
	if len(planWithLoopExecuted.Pending) != 2 {
		t.Fatalf("pending count with loop executed = %d, want 2", len(planWithLoopExecuted.Pending))
	}
}

func TestParallelGapTrackingCrashRecovery(t *testing.T) {
	master, err := replication.NewMasterFromTransactions(testUUIDA, numberedTransactions(testUUIDA, 10), 3)
	if err != nil {
		t.Fatalf("NewMasterFromTransactions failed: %v", err)
	}

	tracker := replication.NewGapTracker(gtidset.MustParse(testUUIDA.String() + ":1-2"))
	for sequence := int64(3); sequence <= 10; sequence++ {
		if err := tracker.Schedule(testGTID(testUUIDA, sequence)); err != nil {
			t.Fatalf("Schedule %d failed: %v", sequence, err)
		}
	}

	commitOrder := []int64{3, 5, 4, 7, 10}
	for _, sequence := range commitOrder {
		if err := tracker.Commit(testGTID(testUUIDA, sequence)); err != nil {
			t.Fatalf("Commit %d failed: %v", sequence, err)
		}
	}

	wantHoles := testUUIDA.String() + ":6:8-9"
	if got := tracker.Holes().String(); got != wantHoles {
		t.Fatalf("Holes = %q, want %q", got, wantHoles)
	}

	snapshot := tracker.Snapshot()
	if wantInFlight := []int64{6, 8, 9}; !reflect.DeepEqual(snapshotSequences(snapshot), wantInFlight) {
		t.Fatalf("in-flight sequences = %v, want %v", snapshotSequences(snapshot), wantInFlight)
	}

	restored := replication.NewGapTrackerFromSnapshot(snapshot)
	recovery, err := replication.RecoverHandshake(master, restored, testLocalUUID)
	if err != nil {
		t.Fatalf("RecoverHandshake failed: %v", err)
	}
	if recovery.Holes.String() != wantHoles {
		t.Fatalf("recovery holes = %q, want %q", recovery.Holes.String(), wantHoles)
	}
	if wantPending := []int64{6, 8, 9}; !reflect.DeepEqual(pendingSequences(recovery.Plan), wantPending) {
		t.Fatalf("recovery pending = %v, want %v", pendingSequences(recovery.Plan), wantPending)
	}

	recoveryCommitOrder := []int64{8, 6, 9}
	for _, sequence := range recoveryCommitOrder {
		if err := restored.Commit(testGTID(testUUIDA, sequence)); err != nil {
			t.Fatalf("recovery Commit %d failed: %v", sequence, err)
		}
	}
	if got := restored.Executed().String(); got != testUUIDA.String()+":1-10" {
		t.Fatalf("recovered executed = %q, want full interval", got)
	}
	if !restored.Holes().Empty() {
		t.Fatalf("holes remain after recovery: %s", restored.Holes().String())
	}
}

func TestGapTrackerConcurrentParallelCommits(t *testing.T) {
	tracker := replication.NewGapTracker(nil)
	const total = 200
	for sequence := int64(1); sequence <= total; sequence++ {
		if err := tracker.Schedule(testGTID(testUUIDA, sequence)); err != nil {
			t.Fatalf("Schedule %d failed: %v", sequence, err)
		}
	}

	var waitGroup sync.WaitGroup
	errorChannel := make(chan error, total)
	for sequence := int64(1); sequence <= total; sequence++ {
		waitGroup.Add(1)
		go func(sequence int64) {
			defer waitGroup.Done()
			if err := tracker.Commit(testGTID(testUUIDA, sequence)); err != nil {
				errorChannel <- err
			}
		}(sequence)
	}
	waitGroup.Wait()
	close(errorChannel)
	for err := range errorChannel {
		t.Errorf("concurrent commit failed: %v", err)
	}

	want := fmt.Sprintf("%s:1-%d", testUUIDA.String(), total)
	if got := tracker.Executed().String(); got != want {
		t.Fatalf("concurrent executed = %q, want %q", got, want)
	}
	if !tracker.Holes().Empty() {
		t.Fatalf("unexpected holes: %s", tracker.Holes().String())
	}
}

func TestCoordinatorHandshakeAndCommit(t *testing.T) {
	master, err := replication.NewMasterFromTransactions(testUUIDA, numberedTransactions(testUUIDA, 4), 2)
	if err != nil {
		t.Fatalf("NewMasterFromTransactions failed: %v", err)
	}
	coordinator := replication.NewCoordinator(master, testLocalUUID, gtidset.MustParse(testUUIDA.String()+":1-2"))

	plan, err := coordinator.Handshake()
	if err != nil {
		t.Fatalf("coordinator Handshake failed: %v", err)
	}
	if want := []int64{3, 4}; !reflect.DeepEqual(pendingSequences(plan), want) {
		t.Fatalf("coordinator pending = %v, want %v", pendingSequences(plan), want)
	}
	for _, item := range plan.Pending {
		if err := coordinator.Commit(item.GTID); err != nil {
			t.Fatalf("coordinator Commit %s failed: %v", item.GTID.String(), err)
		}
	}
	if got := coordinator.Tracker.Executed().String(); got != testUUIDA.String()+":1-4" {
		t.Fatalf("coordinator executed = %q", got)
	}
	if !coordinator.Holes().Empty() {
		t.Fatalf("coordinator holes after committing plan: %s", coordinator.Holes().String())
	}
}

func TestPlanHelpersCommitPlanAndBuilderValidation(t *testing.T) {
	master, err := replication.NewMasterFromTransactions(testUUIDA, numberedTransactions(testUUIDA, 3), 1)
	if err != nil {
		t.Fatalf("NewMasterFromTransactions failed: %v", err)
	}
	if len(master.Files) != 3 {
		t.Fatalf("len(Files) = %d, want 3", len(master.Files))
	}

	plan, err := master.Handshake(replication.HandshakeRequest{ReplicaUUID: testLocalUUID})
	if err != nil {
		t.Fatalf("Handshake without executed set failed: %v", err)
	}
	if len(plan.Pending) != 3 {
		t.Fatalf("pending count = %d, want 3", len(plan.Pending))
	}
	if got := plan.PendingGTIDs().String(); got != testUUIDA.String()+":1-3" {
		t.Fatalf("PendingGTIDs = %q", got)
	}

	tracker := replication.NewGapTracker(nil)
	if err := replication.CommitPlan(tracker, plan); err != nil {
		t.Fatalf("CommitPlan failed: %v", err)
	}
	if got := tracker.Executed().String(); got != testUUIDA.String()+":1-3" {
		t.Fatalf("tracker executed = %q", got)
	}
	if len(tracker.InFlight()) != 0 {
		t.Fatalf("InFlight after CommitPlan = %v, want empty", tracker.InFlight())
	}

	_, _, err = replication.BuildFiles([]replication.Transaction{{
		GTID: testGTID(testUUIDA, 0),
	}}, replication.BuildOptions{})
	if err == nil {
		t.Fatal("BuildFiles with sequence 0 expected an error")
	}

	if err := master.PurgeFilesBefore(-1); err == nil {
		t.Fatal("PurgeFilesBefore(-1) expected an error")
	}
	if err := master.PurgeFilesBefore(99); err == nil {
		t.Fatal("PurgeFilesBefore(99) expected an error")
	}
}
