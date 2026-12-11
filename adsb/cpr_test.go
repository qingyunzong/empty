package adsb

import (
	"errors"
	"math"
	"testing"
	"time"
)

func TestDecodeIdentificationKLM(t *testing.T) {
	frame, err := DecodeFrame(mustHex(t, knownKLMFrame))
	if err != nil {
		t.Fatal(err)
	}
	callsign, category, err := DecodeIdentification(frame)
	if err != nil {
		t.Fatalf("DecodeIdentification: %v", err)
	}
	if callsign != "KLM1023" {
		t.Fatalf("callsign = %q, want KLM1023", callsign)
	}
	if category != 0 {
		t.Fatalf("emitter category = %d, want 0", category)
	}
}

func TestAirbornePositionKnownPair(t *testing.T) {
	evenFrame, err := DecodeFrame(mustHex(t, cprEvenFrame))
	if err != nil {
		t.Fatal(err)
	}
	oddFrame, err := DecodeFrame(mustHex(t, cprOddFrame))
	if err != nil {
		t.Fatal(err)
	}

	even, err := ParseAirbornePosition(evenFrame)
	if err != nil {
		t.Fatalf("ParseAirbornePosition even: %v", err)
	}
	odd, err := ParseAirbornePosition(oddFrame)
	if err != nil {
		t.Fatalf("ParseAirbornePosition odd: %v", err)
	}

	if even.TC != 11 || even.Odd || even.CPRLatitude != 93000 || even.CPRLongitude != 51372 {
		t.Fatalf("unexpected even report: %+v", even)
	}
	if odd.TC != 11 || !odd.Odd || odd.CPRLatitude != 74158 || odd.CPRLongitude != 50194 {
		t.Fatalf("unexpected odd report: %+v", odd)
	}
	if !even.AltitudeDecoded || even.AltitudeFeet != 38000 || !even.QBit {
		t.Fatalf("altitude decode = %+v", even)
	}

	pair, err := DecodeCPRPair(even.CPRLatitude, even.CPRLongitude, odd.CPRLatitude, odd.CPRLongitude)
	if err != nil {
		t.Fatalf("DecodeCPRPair: %v", err)
	}
	if pair.J != 8 || pair.M != 0 || pair.NL != 36 {
		t.Fatalf("pair indices J=%d M=%d NL=%d, want 8/0/36", pair.J, pair.M, pair.NL)
	}
	const wantLat = 52.2572021484375
	const wantLon = 3.91937255859375
	if math.Abs(pair.Even.Latitude-wantLat) > 1e-9 || math.Abs(pair.Even.Longitude-wantLon) > 1e-9 {
		t.Fatalf("even position = %.12f, %.12f; want %.12f, %.12f",
			pair.Even.Latitude, pair.Even.Longitude, wantLat, wantLon)
	}

	base := time.Unix(1700000000, 0)
	even.Time = base.Add(6 * time.Second) // Timestamp order is inverted relative to parity arrival.
	odd.Time = base
	paired, err := PairPosition(even, odd, DefaultCPRPairWindow, false)
	if err != nil {
		t.Fatalf("PairPosition inverted window: %v", err)
	}
	if !paired.Reordered || paired.SelectedOdd || paired.Selected != pair.Even {
		t.Fatalf("inverted time selection wrong: %+v", paired)
	}

	even.Time = base
	odd.Time = base.Add(11 * time.Second)
	if _, err := PairPosition(even, odd, DefaultCPRPairWindow, false); !errors.Is(err, ErrCPRTimeWindow) {
		t.Fatalf("11s gap error = %v, want ErrCPRTimeWindow", err)
	}

	if _, err := PairPosition(odd, even, DefaultCPRPairWindow, false); !errors.Is(err, ErrCPRParity) {
		t.Fatalf("swapped parity error = %v, want ErrCPRParity", err)
	}

	if _, err := DecodeCPRPair(CPRModulus, 0, 0, 0); !errors.Is(err, ErrInvalidCPR) {
		t.Fatalf("out-of-range CPR error = %v", err)
	}
}

func encodeTestCPR(latitude, longitude float64, odd bool) (uint32, uint32) {
	dLatitude := 360.0 / 60.0
	if odd {
		dLatitude = 360.0 / float64(4*CPRNZ-1)
	}
	latIndex := math.Floor(latitude / dLatitude)
	latFraction := latitude/dLatitude - latIndex
	latRaw := uint32(math.Round(latFraction * CPRModulus))
	if latRaw >= CPRModulus {
		latRaw -= CPRModulus
	}

	nl := cprNL(latitude)
	zones := maxInt(nl, 1)
	if odd {
		zones = maxInt(nl-1, 1)
	}
	dLongitude := 360.0 / float64(zones)
	normalizedLongitude := math.Mod(longitude, 360.0)
	if normalizedLongitude < 0 {
		normalizedLongitude += 360.0
	}
	lonIndex := math.Floor(normalizedLongitude / dLongitude)
	lonFraction := normalizedLongitude/dLongitude - lonIndex
	lonRaw := uint32(math.Round(lonFraction * CPRModulus))
	if lonRaw >= CPRModulus {
		lonRaw -= CPRModulus
	}
	return latRaw, lonRaw
}

func TestCPRPairRoundTripWorld(t *testing.T) {
	coordinates := []Position{
		{Latitude: 52.2572, Longitude: 3.91937},
		{Latitude: 40.7128, Longitude: -74.0060},
		{Latitude: -33.8688, Longitude: 151.2093},
		{Latitude: 0, Longitude: 0},
		{Latitude: 25.0330, Longitude: 121.5654},
		{Latitude: 89.25, Longitude: 179.5},
		{Latitude: -89.25, Longitude: -179.5},
	}
	for _, wanted := range coordinates {
		evenLat, evenLon := encodeTestCPR(wanted.Latitude, wanted.Longitude, false)
		oddLat, oddLon := encodeTestCPR(wanted.Latitude, wanted.Longitude, true)
		pair, err := DecodeCPRPair(evenLat, evenLon, oddLat, oddLon)
		if err != nil {
			t.Fatalf("%+v: %v", wanted, err)
		}
		wantLongitude := normalizeLongitude(wanted.Longitude)
		if math.Abs(pair.Even.Latitude-wanted.Latitude) > 2e-4 {
			t.Errorf("%+v even latitude = %.8f", wanted, pair.Even.Latitude)
		}
		if math.Abs(pair.Even.Longitude-wantLongitude) > 2e-4 {
			t.Errorf("%+v even longitude = %.8f want %.8f", wanted, pair.Even.Longitude, wantLongitude)
		}
		if math.Abs(pair.Odd.Latitude-wanted.Latitude) > 2e-4 {
			t.Errorf("%+v odd latitude = %.8f", wanted, pair.Odd.Latitude)
		}
		if math.Abs(pair.Odd.Longitude-wantLongitude) > 2e-4 {
			t.Errorf("%+v odd longitude = %.8f want %.8f", wanted, pair.Odd.Longitude, wantLongitude)
		}
	}
}

func TestParsePositionRejectsWrongType(t *testing.T) {
	frame, err := DecodeFrame(mustHex(t, knownKLMFrame)) // TC=4 identification.
	if err != nil {
		t.Fatal(err)
	}
	if _, err := ParseAirbornePosition(frame); !errors.Is(err, ErrNotAirbornePosition) {
		t.Fatalf("position parse error = %v, want ErrNotAirbornePosition", err)
	}
}
