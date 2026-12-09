package segreg

import (
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
)

// SweepReport is the result of reconciling a store directory against its
// manifest and retirement journal.
type SweepReport struct {
	Live           []ID  // manifest entries whose files exist
	PendingDeletes []ID  // journal entries, carried into the in-memory queue
	OrphansRemoved []ID  // segment files referenced by neither manifest nor journal
	Missing        []ID  // manifest entries with no physical file
	OrphanBytes    int64 // size of removed orphan files
	BytesReclaimed int64 // total bytes removed during the sweep
	pendingRecords []retireRecord
}

// SweepDir performs an offline orphan reconciliation against dir without
// opening a registry. It removes physical segment files that neither the
// manifest nor the retirement journal knows about and reports the outcome.
func SweepDir(dir string) (SweepReport, error) {
	return reconcileOpen(dir)
}

// reconcileOpen loads manifest and journal, scans the directory, deletes
// orphan segment files, and rewrites the journal so it only carries deletes
// whose physical files still exist.
func reconcileOpen(dir string) (SweepReport, error) {
	live, err := readManifest(filepath.Join(dir, manifestName))
	if err != nil {
		return SweepReport{}, err
	}
	pending, err := readJournal(filepath.Join(dir, journalName))
	if err != nil {
		return SweepReport{}, err
	}

	liveSet := make(map[ID]struct{}, len(live))
	for _, id := range live {
		liveSet[id] = struct{}{}
	}

	entries, err := os.ReadDir(dir)
	if err != nil {
		return SweepReport{}, err
	}

	var report SweepReport
	onDisk := make(map[ID]int64)
	for _, entry := range entries {
		if entry.IsDir() {
			continue
		}
		id, ok := parseSegmentName(entry.Name())
		if !ok {
			continue
		}
		info, err := entry.Info()
		if err != nil {
			return report, err
		}
		onDisk[id] = info.Size()
	}

	// Orphans: on disk but neither live nor pending deletion.
	var orphanIDs []ID
	for id, size := range onDisk {
		if _, isLive := liveSet[id]; isLive {
			continue
		}
		if _, isPending := pending[id]; isPending {
			continue
		}
		orphanIDs = append(orphanIDs, id)
		path := segmentPath(dir, id)
		if err := os.Remove(path); err != nil && !os.IsNotExist(err) {
			return report, err
		}
		report.OrphansRemoved = append(report.OrphansRemoved, id)
		report.OrphanBytes += size
	}

	// Missing live segments are reported, not silently fabricated.
	for _, id := range live {
		if _, ok := onDisk[id]; !ok {
			report.Missing = append(report.Missing, id)
			continue
		}
		report.Live = append(report.Live, id)
	}

	// Journal entries whose files are already gone can be dropped; the rest
	// remain pending and will be re-enqueued by Open.
	var stillPending []retireRecord
	for id, gen := range pending {
		if _, ok := onDisk[id]; !ok {
			continue
		}
		if _, isLive := liveSet[id]; isLive {
			// Manifest regained authority over the segment (crash before
			// manifest rewrite); trust the manifest.
			continue
		}
		report.PendingDeletes = append(report.PendingDeletes, id)
		stillPending = append(stillPending, retireRecord{ID: id, Generation: gen})
	}
	report.pendingRecords = stillPending

	if len(stillPending) != len(pending) {
		if err := rewriteJournalFile(filepath.Join(dir, journalName), stillPending); err != nil {
			return report, err
		}
	}

	sort.Slice(report.OrphansRemoved, func(i, j int) bool { return report.OrphansRemoved[i] < report.OrphansRemoved[j] })
	sort.Slice(report.Missing, func(i, j int) bool { return report.Missing[i] < report.Missing[j] })
	sort.Slice(report.PendingDeletes, func(i, j int) bool { return report.PendingDeletes[i] < report.PendingDeletes[j] })
	report.BytesReclaimed = report.OrphanBytes
	return report, nil
}

func rewriteJournalFile(path string, records []retireRecord) error {
	if len(records) == 0 {
		err := os.Remove(path)
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	return writeAtomicJournalLines(path, records)
}

func parseSegmentName(name string) (ID, bool) {
	if !strings.HasPrefix(name, segPrefix) || !strings.HasSuffix(name, segSuffix) {
		return 0, false
	}
	mid := name[len(segPrefix) : len(name)-len(segSuffix)]
	v, err := strconv.ParseUint(mid, 10, 64)
	if err != nil {
		return 0, false
	}
	return ID(v), true
}
