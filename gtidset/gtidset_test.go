package gtidset_test

import (
	"math"
	"strconv"
	"strings"
	"testing"

	"prescreen.local/ps-8c115a2a69/gtidset"
)

const (
	uuidAText         = "11111111-1111-1111-1111-111111111111"
	uuidBText         = "22222222-2222-2222-2222-222222222222"
	uuidCText         = "33333333-3333-3333-3333-333333333333"
	uuidDText         = "44444444-4444-4444-4444-444444444444"
	maxInt64Text      = "9223372036854775807"
	overflowInt64Text = "9223372036854775808"
)

func mustUUID(t *testing.T, text string) gtidset.UUID {
	t.Helper()
	value, err := gtidset.ParseUUID(text)
	if err != nil {
		t.Fatalf("ParseUUID(%q) returned error: %v", text, err)
	}
	return value
}

func TestParseNormalizesCaseUUIDOrderAndAdjacentIntervals(t *testing.T) {
	input := strings.Join([]string{
		strings.ToUpper(uuidBText) + ":1-3:5-7",
		strings.ToUpper(uuidAText) + ":10-20:1-5:6-9",
	}, ",")

	got := gtidset.MustParse(input).String()
	want := uuidAText + ":1-20," + uuidBText + ":1-3:5-7"
	if got != want {
		t.Fatalf("normalized set mismatch\nwant: %s\ngot:  %s", want, got)
	}

	noDashUpper := strings.ReplaceAll(strings.ToUpper(uuidAText), "-", "")
	parsed, err := gtidset.Parse(noDashUpper + ":42")
	if err != nil {
		t.Fatalf("Parse without dashes failed: %v", err)
	}
	if got := parsed.String(); got != uuidAText+":42" {
		t.Fatalf("undashed UUID canonicalization mismatch: got %q", got)
	}

	uuidValue := mustUUID(t, strings.ToUpper(uuidAText))
	if got := uuidValue.String(); got != uuidAText {
		t.Fatalf("UUID.String() = %q, want %q", got, uuidAText)
	}
}

func TestParseRejectsMalformedAndInvalidIntervals(t *testing.T) {
	invalidInputs := []string{
		"",
		"not-a-uuid:1",
		uuidAText + ":",
		uuidAText + ":1-",
		uuidAText + ":-2",
		uuidAText + ":5-4",
		uuidAText + ":0",
		uuidAText + ":-1",
		uuidAText + ":1-x",
		uuidAText + ":1-2-3",
		uuidAText + ":" + overflowInt64Text,
		uuidAText + ":1-" + overflowInt64Text,
		uuidAText + ":" + maxInt64Text + "-" + overflowInt64Text,
		uuidAText + ":1,," + uuidBText + ":2",
		"12345678-1234-1234-1234-12345678901:1",
	}

	for _, input := range invalidInputs {
		t.Run(input, func(t *testing.T) {
			if _, err := gtidset.Parse(input); err == nil {
				t.Fatalf("Parse(%q) expected an error, got nil", input)
			}
		})
	}
}

func TestSequenceBoundaryInt64Max(t *testing.T) {
	maxText := maxInt64Text
	fullRange := gtidset.MustParse(uuidAText + ":1-" + maxText)
	uuidValue := mustUUID(t, uuidAText)
	if !fullRange.Contains(uuidValue, 1) || !fullRange.Contains(uuidValue, math.MaxInt64) {
		t.Fatal("interval [1, MaxInt64] must contain both boundary sequences")
	}

	adjacentMax := gtidset.MustParse(
		uuidAText + ":" + strconv.FormatInt(math.MaxInt64-1, 10) + ":" + maxText,
	)
	want := uuidAText + ":" + strconv.FormatInt(math.MaxInt64-1, 10) + "-" + maxText
	if got := adjacentMax.String(); got != want {
		t.Fatalf("adjacent MaxInt64 intervals not merged: got %q want %q", got, want)
	}

	set := gtidset.New()
	if err := set.AddGTID(gtidset.GTID{UUID: uuidValue, Sequence: math.MaxInt64}); err != nil {
		t.Fatalf("AddGTID(MaxInt64) failed: %v", err)
	}
	maxSequence := int64(math.MaxInt64)
	overflow := maxSequence + 1
	if err := set.AddGTID(gtidset.GTID{UUID: uuidValue, Sequence: overflow}); err == nil {
		t.Fatal("AddGTID with wrapped/out-of-range sequence expected an error")
	}

	if _, err := gtidset.ParseSequence(overflowInt64Text); err == nil {
		t.Fatal("ParseSequence(MaxInt64+1) expected an error")
	}
}

func TestMultiUUIDSetAlgebra(t *testing.T) {
	a := gtidset.MustParse(strings.Join([]string{
		uuidAText + ":1-10:20-30",
		uuidBText + ":1-100",
		uuidCText + ":1-10",
	}, ","))
	b := gtidset.MustParse(strings.Join([]string{
		uuidAText + ":5-15:25-35",
		uuidBText + ":50-60",
		uuidCText + ":5-6",
		uuidDText + ":1",
	}, ","))

	unionWant := strings.Join([]string{
		uuidAText + ":1-15:20-35",
		uuidBText + ":1-100",
		uuidCText + ":1-10",
		uuidDText + ":1",
	}, ",")
	if got := a.Union(b).String(); got != unionWant {
		t.Fatalf("Union mismatch\nwant: %s\ngot:  %s", unionWant, got)
	}

	intersectWant := strings.Join([]string{
		uuidAText + ":5-10:25-30",
		uuidBText + ":50-60",
		uuidCText + ":5-6",
	}, ",")
	common := a.Intersect(b)
	if got := common.String(); got != intersectWant {
		t.Fatalf("Intersect mismatch\nwant: %s\ngot:  %s", intersectWant, got)
	}
	if !common.SubsetOf(a) || !common.SubsetOf(b) {
		t.Fatal("intersection must be a subset of both operands")
	}

	differenceWant := strings.Join([]string{
		uuidAText + ":1-4:20-24",
		uuidBText + ":1-49:61-100",
		uuidCText + ":1-4:7-10",
	}, ",")
	if got := a.Difference(b).String(); got != differenceWant {
		t.Fatalf("Difference mismatch\nwant: %s\ngot:  %s", differenceWant, got)
	}

	if !a.SubsetOf(a.Union(b)) {
		t.Fatal("A must be a subset of A ∪ B")
	}
	if b.SubsetOf(a) {
		t.Fatal("B is not a subset of A because it contains D and additional ranges")
	}
	if !gtidset.New().SubsetOf(a) {
		t.Fatal("empty set must be a subset")
	}
	if a.SubsetOf(gtidset.New()) {
		t.Fatal("non-empty set must not be a subset of empty set")
	}
	if !common.Equal(gtidset.MustParse(intersectWant)) {
		t.Fatal("Equal did not recognize equivalent normalized sets")
	}
}

func TestMutableAddSubtractAndSubsetBoundaries(t *testing.T) {
	left := gtidset.MustParse(uuidAText + ":1-5")
	right := gtidset.MustParse(uuidAText + ":6-10")
	returned := left.Add(right)
	if returned != left {
		t.Fatal("Add should mutate and return the receiver")
	}
	if got := left.String(); got != uuidAText+":1-10" {
		t.Fatalf("adjacent Add merge = %q", got)
	}

	set := gtidset.MustParse(uuidAText + ":1-10")
	cut := gtidset.MustParse(uuidAText + ":3-7")
	set.Subtract(cut)
	if got := set.String(); got != uuidAText+":1-2:8-10" {
		t.Fatalf("Subtract result = %q", got)
	}

	full := gtidset.MustParse(uuidAText + ":1-10")
	withHole := gtidset.MustParse(uuidAText + ":1-4:6-10")
	if full.SubsetOf(withHole) {
		t.Fatal("interval containing missing sequence 5 must not be subset")
	}
	if !withHole.SubsetOf(full) {
		t.Fatal("hole-containing set is still a subset of the full interval")
	}

	parsedGTID, err := gtidset.ParseGTID(strings.ToUpper(uuidAText) + ":7")
	if err != nil {
		t.Fatalf("ParseGTID failed: %v", err)
	}
	if parsedGTID.String() != uuidAText+":7" {
		t.Fatalf("ParseGTID canonical string = %q", parsedGTID.String())
	}
}
