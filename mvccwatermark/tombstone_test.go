package mvccwatermark

import "testing"

func TestEvaluateTombstoneTable(t *testing.T) {
	tests := []struct {
		name string
		in   TombstoneInput
		want TombstoneVerdict
	}{
		{
			name: "high layer marker over older lower value always retained",
			in: TombstoneInput{
				TombstoneSeq: 20, Layer: 0, Bottommost: false,
				OlderValueRemains: true, Watermark: NoWatermark,
			},
			want: TombstoneRetain,
		},
		{
			name: "propagated lower marker allows upper copy drop",
			in: TombstoneInput{
				TombstoneSeq: 20, Layer: 0, Bottommost: false,
				LowerTombstonePropagated: true, OlderValueRemains: true,
				Watermark: 1,
			},
			want: TombstoneDropPropagated,
		},
		{
			name: "bottom marker reclaims all history at safe watermark",
			in: TombstoneInput{
				TombstoneSeq: 20, Layer: 2, Bottommost: true,
				AllOlderVersionsReclaimed: true, Watermark: 20,
			},
			want: TombstoneDropReclaimed,
		},
		{
			name: "bottom marker retained while old snapshot precedes delete",
			in: TombstoneInput{
				TombstoneSeq: 20, Layer: 2, Bottommost: true,
				AllOlderVersionsReclaimed: true, Watermark: 19,
			},
			want: TombstoneRetain,
		},
		{
			name: "non-bottom marker without full compaction retained",
			in: TombstoneInput{
				TombstoneSeq: 20, Layer: 1, Bottommost: false,
				AllOlderVersionsReclaimed: true, Watermark: NoWatermark,
			},
			want: TombstoneRetain,
		},
		{
			name: "full layer compaction reclaims marker without active views",
			in: TombstoneInput{
				TombstoneSeq: 20, Layer: 0, Bottommost: false,
				AllLayersCompacted: true, AllOlderVersionsReclaimed: true,
				Watermark: NoWatermark,
			},
			want: TombstoneDropReclaimed,
		},
		{
			name: "all history not reclaimed retained even without watermark",
			in: TombstoneInput{
				TombstoneSeq: 20, Layer: 2, Bottommost: true,
				AllOlderVersionsReclaimed: false, Watermark: NoWatermark,
			},
			want: TombstoneRetain,
		},
		{
			name: "invalid sequence retained",
			in:   TombstoneInput{TombstoneSeq: InvalidSeq},
			want: TombstoneRetain,
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			decision := EvaluateTombstone(tt.in)
			if decision.Verdict != tt.want {
				t.Fatalf("verdict = %s (%s), want %s",
					decision.Verdict, decision.Reason, tt.want)
			}
			if tt.want == TombstoneRetain && !ShouldRetainTombstone(tt.in) {
				t.Fatal("ShouldRetainTombstone returned false for retain verdict")
			}
		})
	}
}
