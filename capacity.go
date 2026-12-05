package boundedhash

import (
	"math"
	"math/big"
)

func ratFromFloat(value float64) (*big.Rat, bool) {
	if math.IsNaN(value) || math.IsInf(value, 0) {
		return nil, false
	}
	rat := new(big.Rat).SetFloat64(value)
	if rat == nil {
		return nil, false
	}
	return rat, true
}

// capacityAt returns ceil(c * totalLoad * weight / totalWeight) using exact
// rational arithmetic for the floating-point configuration values. The result
// is the hard admission ceiling used by the bounded-load router.
func capacityAt(totalLoad int64, weight *big.Rat, totalWeight, factor *big.Rat) int64 {
	if totalLoad <= 0 || weight == nil || totalWeight == nil || factor == nil || totalWeight.Sign() == 0 {
		return 0
	}

	value := new(big.Rat).Mul(factor, big.NewRat(totalLoad, 1))
	value.Mul(value, weight)
	value.Quo(value, totalWeight)

	numerator := value.Num()
	denominator := value.Denom()
	quotient := new(big.Int).Quo(numerator, denominator)
	remainder := new(big.Int).Rem(numerator, denominator)
	if remainder.Sign() != 0 {
		quotient.Add(quotient, big.NewInt(1))
	}
	if !quotient.IsInt64() {
		return 1<<63 - 1
	}
	return quotient.Int64()
}

// CapacityForLoad is the exported pure form of the weighted capacity formula.
// weight and totalWeight use the same units; factor is c and must be > 1.
func CapacityForLoad(totalLoad int64, weight, totalWeight float64, factor float64) int64 {
	weightRat, ok := ratFromFloat(weight)
	if !ok {
		return 0
	}
	totalRat, ok := ratFromFloat(totalWeight)
	if !ok {
		return 0
	}
	factorRat, ok := ratFromFloat(factor)
	if !ok {
		return 0
	}
	return capacityAt(totalLoad, weightRat, totalRat, factorRat)
}
