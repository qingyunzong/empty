package ssa

import (
	"errors"
	"fmt"
	"sort"
	"strings"
	"sync"
	"time"
)

// ErrEmptyManager is returned when an Apply request has no field manager name.
var ErrEmptyManager = errors.New("ssa: field manager name must not be empty")

// Engine is an embeddable server-side-apply arbitration engine. It owns the
// current resource object and the per-manager structured FieldSets derived
// from metadata.managedFields.
type Engine struct {
	mu        sync.Mutex
	object    map[string]any
	managers  map[string]*ManagedField
	order     []string
	extractor *Extractor
	now       func() time.Time
}

// EngineOption configures an Engine at construction.
type EngineOption func(*Engine)

// WithExtractor replaces the default list-detecting extractor.
func WithExtractor(extractor *Extractor) EngineOption {
	return func(engine *Engine) {
		engine.extractor = extractor
	}
}

// WithClock supplies the clock used for managed-field timestamps.
func WithClock(now func() time.Time) EngineOption {
	return func(engine *Engine) {
		engine.now = now
	}
}

// NewEngine creates an engine for the current resource object. Any existing
// metadata.managedFields entries are loaded into the ownership tables.
func NewEngine(object map[string]any, options ...EngineOption) *Engine {
	engine := &Engine{
		object:    map[string]any{},
		managers:  make(map[string]*ManagedField),
		extractor: NewExtractor(),
		now:       time.Now,
	}
	if normalized, ok := normalizeValue(object).(map[string]any); ok {
		engine.object = cloneObject(normalized)
	}
	engine.loadManagedFields()
	for _, option := range options {
		option(engine)
	}
	return engine
}

// ExtractApplySet is a convenience helper for extracting an ApplySet without
// constructing an Engine.
func ExtractApplySet(object map[string]any, options ...ExtractOption) (*ApplySet, error) {
	return NewExtractor(options...).Extract(object)
}

// PathChange records a terminal write whose value differs from the online value.
type PathChange struct {
	Path Path
	Old  any
	New  any
}

// Path is an alias kept for readable result definitions; it is FieldPath.
type Path = FieldPath

// OwnershipTransfer records one path transferred from one manager to another.
type OwnershipTransfer struct {
	Path Path
	From string
	To   string
}

const (
	// DanglingPruned means a dangling path had no other owner and was deleted.
	DanglingPruned = "pruned"
	// DanglingRetainedShared means a dangling path is still owned by another manager.
	DanglingRetainedShared = "retained-shared"
)

// DanglingFieldReport explains the arbitration result for one dropped path.
type DanglingFieldReport struct {
	Path        Path
	Action      string
	OtherOwners []string
}

// ApplyResult is the detailed outcome of a successful Apply. When force=true
// resolves conflicts, those conflicts are reported in Conflicts and transfers
// are recorded in Transfers.
type ApplyResult struct {
	Manager         string
	Force           bool
	ApplySet        *ApplySet
	Previous        *FieldSet
	Dangling        *FieldSet
	Changes         []PathChange
	Conflicts       []Conflict
	Transfers       []OwnershipTransfer
	DanglingReports []DanglingFieldReport
	PrunedPaths     []Path
	RetainedShared  []Path
}

// Apply extracts partialObject as the applicant's new ApplySet and performs
// dangling-field arbitration, conflict detection, optional force transfer and
// merge. A non-forced conflict returns *ConflictError before any state changes.
func (e *Engine) Apply(managerName string, force bool, partialObject map[string]any) (*ApplyResult, error) {
	e.mu.Lock()
	defer e.mu.Unlock()

	if strings.TrimSpace(managerName) == "" {
		return nil, ErrEmptyManager
	}
	if e.extractor == nil {
		e.extractor = NewExtractor()
	}

	applySet, err := e.extractor.Extract(normalizeValue(partialObject))
	if err != nil {
		return nil, err
	}

	state := e.snapshotLocked()
	previous := state.fields(managerName).Clone()
	dangling := previous.Difference(applySet.Fields)

	result := &ApplyResult{
		Manager:  managerName,
		Force:    force,
		ApplySet: applySet,
		Previous: previous,
		Dangling: dangling,
	}

	conflicts, changes := detectConflicts(state, managerName, applySet.Writes)
	result.Changes = changes
	if len(conflicts) > 0 && !force {
		return nil, &ConflictError{Conflicts: conflicts}
	}
	result.Conflicts = conflicts

	for _, conflict := range conflicts {
		for _, holder := range conflict.Holders {
			holderRecord := state.managers[holder]
			if holderRecord == nil || holderRecord.Fields == nil {
				continue
			}
			holderRecord.Fields = holderRecord.Fields.Difference(NewFieldSet(conflict.Path))
			result.Transfers = append(result.Transfers, OwnershipTransfer{
				Path: conflict.Path.Clone(),
				From: holder,
				To:   managerName,
			})
		}
	}

	unsharedDangling := NewFieldSet()
	for _, path := range sortPathsForPrune(dangling.Paths()) {
		otherOwners := state.otherOwners(managerName, path)
		report := DanglingFieldReport{Path: path.Clone(), OtherOwners: otherOwners}

		if len(otherOwners) > 0 {
			report.Action = DanglingRetainedShared
			result.DanglingReports = append(result.DanglingReports, report)
			result.RetainedShared = append(result.RetainedShared, path.Clone())
			continue
		}

		report.Action = DanglingPruned
		result.DanglingReports = append(result.DanglingReports, report)
		result.PrunedPaths = append(result.PrunedPaths, path.Clone())
		unsharedDangling.Add(path)
	}

	for _, root := range maximalUnsharedPaths(unsharedDangling) {
		if err := deleteObjectPath(state.object, root); err != nil {
			return nil, fmt.Errorf("ssa: prune dangling path %s: %w", root, err)
		}
	}

	for _, write := range applySet.Writes {
		if err := setObjectPath(state.object, write.Path, write.Value); err != nil {
			return nil, fmt.Errorf("ssa: apply path %s: %w", write.Path, err)
		}
	}

	record := state.managers[managerName]
	if record == nil {
		record = &ManagedField{Manager: managerName}
		state.managers[managerName] = record
		state.order = append(state.order, managerName)
	}
	record.Fields = applySet.Fields.Clone()
	record.Operation = "Apply"
	if e.now != nil {
		now := e.now()
		record.Time = &now
	} else {
		now := time.Now().UTC()
		record.Time = &now
	}

	renderManagedFields(state.object, state.managers, state.order)
	state.commit(e)
	return result, nil
}

// Object returns a deep copy of the current object, including the rendered
// metadata.managedFields ownership records.
func (e *Engine) Object() map[string]any {
	e.mu.Lock()
	defer e.mu.Unlock()
	return cloneObject(e.object)
}

// ManagedFields returns deep copies of all manager records in stable order.
func (e *Engine) ManagedFields() []ManagedField {
	e.mu.Lock()
	defer e.mu.Unlock()
	result := make([]ManagedField, 0, len(e.order))
	for _, name := range e.order {
		if record, ok := e.managers[name]; ok && record != nil {
			result = append(result, record.Clone())
		}
	}
	return result
}

// Managers returns all known manager names in stable order.
func (e *Engine) Managers() []string {
	e.mu.Lock()
	defer e.mu.Unlock()
	return append([]string{}, e.order...)
}

// FieldSet returns a deep copy of one manager's owned paths.
func (e *Engine) FieldSet(managerName string) *FieldSet {
	e.mu.Lock()
	defer e.mu.Unlock()
	record := e.managers[managerName]
	if record == nil {
		return NewFieldSet()
	}
	return record.Fields.Clone()
}

// Owners returns sorted manager names that own the exact path.
func (e *Engine) Owners(path FieldPath) []string {
	e.mu.Lock()
	defer e.mu.Unlock()
	return ownersFromManagers(e.managers, path)
}

// OwnersString parses a path and returns its owners.
func (e *Engine) OwnersString(pathText string) ([]string, error) {
	path, err := ParsePath(pathText)
	if err != nil {
		return nil, err
	}
	return e.Owners(path), nil
}

func (e *Engine) loadManagedFields() {
	metadata, ok := e.object["metadata"].(map[string]any)
	if !ok || metadata == nil {
		return
	}
	rawEntries, ok := metadata["managedFields"].([]any)
	if !ok {
		return
	}
	for _, rawEntry := range rawEntries {
		entry, ok := rawEntry.(map[string]any)
		if !ok {
			continue
		}
		record, err := managedFieldFromEntry(entry)
		if err != nil || record == nil {
			continue
		}
		if _, exists := e.managers[record.Manager]; exists {
			continue
		}
		e.managers[record.Manager] = record
		e.order = append(e.order, record.Manager)
	}
}

type engineSnapshot struct {
	object   map[string]any
	managers map[string]*ManagedField
	order    []string
}

func (e *Engine) snapshotLocked() engineSnapshot {
	managers := make(map[string]*ManagedField, len(e.managers))
	for name, record := range e.managers {
		cloned := record.Clone()
		managers[name] = &cloned
	}
	return engineSnapshot{
		object:   cloneObject(e.object),
		managers: managers,
		order:    append([]string{}, e.order...),
	}
}

func (s engineSnapshot) commit(engine *Engine) {
	engine.object = s.object
	engine.managers = s.managers
	engine.order = s.order
}

func (s engineSnapshot) fields(managerName string) *FieldSet {
	record := s.managers[managerName]
	if record == nil || record.Fields == nil {
		return NewFieldSet()
	}
	return record.Fields
}

func (s engineSnapshot) otherOwners(applicant string, path FieldPath) []string {
	holders := ownersFromManagers(s.managers, path)
	result := make([]string, 0, len(holders))
	for _, holder := range holders {
		if holder != applicant {
			result = append(result, holder)
		}
	}
	return result
}

func ownersFromManagers(managers map[string]*ManagedField, path FieldPath) []string {
	holders := make([]string, 0)
	for name, record := range managers {
		if record == nil || record.Fields == nil {
			continue
		}
		if record.Fields.Contains(path) {
			holders = append(holders, name)
		}
	}
	sort.Strings(holders)
	return holders
}

func detectConflicts(state engineSnapshot, applicant string, writes []Write) ([]Conflict, []PathChange) {
	conflicts := make([]Conflict, 0)
	changes := make([]PathChange, 0)

	for _, write := range writes {
		current, exists := lookupPath(state.object, write.Path)
		if exists && ValuesEqual(current, write.Value) {
			continue
		}

		oldValue := any(nil)
		if exists {
			oldValue = current
		}
		changes = append(changes, PathChange{
			Path: write.Path.Clone(),
			Old:  oldValue,
			New:  write.Value,
		})

		holders := state.otherOwners(applicant, write.Path)
		if len(holders) > 0 {
			conflicts = append(conflicts, Conflict{
				Path:       write.Path.Clone(),
				PathString: write.Path.String(),
				Holders:    holders,
				Current:    oldValue,
				Proposed:   write.Value,
			})
		}
	}

	sort.SliceStable(conflicts, func(i, j int) bool {
		return conflicts[i].PathString < conflicts[j].PathString
	})
	return conflicts, changes
}
