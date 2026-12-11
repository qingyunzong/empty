package adsb

import (
	"errors"
	"math"
	"time"
)

const (
	// CPRNZ is the CPR latitude zone parameter from ICAO Annex 10.
	CPRNZ = 15
	// DefaultCPRPairWindow is the maximum accepted airborne even/odd gap.
	DefaultCPRPairWindow = 10 * time.Second
)

var (
	// ErrInvalidCPR is returned when a CPR coordinate is outside its 17-bit range.
	ErrInvalidCPR = errors.New("adsb: invalid CPR coordinate")
	// ErrCPRTimeWindow is returned when an even/odd pair exceeds the time window.
	ErrCPRTimeWindow = errors.New("adsb: CPR even/odd frames are outside the time window")
	// ErrNotAirbornePosition is returned when a ME is not TC 9..18 position.
	ErrNotAirbornePosition = errors.New("adsb: message is not an airborne CPR position")
	// ErrCPRParity is returned when a CPR pair does not contain one even and one odd report.
	ErrCPRParity = errors.New("adsb: CPR pair requires one even and one odd frame")
	// ErrMessageType is returned when a ME has an unsupported type code.
	ErrMessageType = errors.New("adsb: unsupported ADS-B message type code")
)

// Position is a geographic coordinate in decimal degrees. Longitude is
// normalized to [-180, 180).
type Position struct {
	Latitude  float64
	Longitude float64
}

// PositionReport contains the decoded airborne-position fields and raw CPR
// coordinates needed for global pairing.
type PositionReport struct {
	TC                  uint8
	SurveillanceStatus  uint8
	SingleAntenna       bool
	AltitudeRaw         uint16
	QBit                bool
	AltitudeFeet        int
	AltitudeDecoded     bool
	TimeSynchronization bool
	Odd                 bool
	CPRLatitude         uint32
	CPRLongitude        uint32
	Time                time.Time
}

// CPRPair is the globally resolved result from one even and one odd report.
type CPRPair struct {
	J           int
	M           int
	NL          int
	Even        Position
	Odd         Position
	Selected    Position
	SelectedOdd bool
	TimeGap     time.Duration
	Reordered   bool
}

// DecodeCPRPair resolves globally unambiguous coordinates from raw 17-bit CPR
// values. The returned Even and Odd coordinates are the two frame-local
// reconstructions after common zone-index resolution.
func DecodeCPRPair(evenLat, evenLon, oddLat, oddLon uint32) (*CPRPair, error) {
	if evenLat >= CPRModulus || evenLon >= CPRModulus || oddLat >= CPRModulus || oddLon >= CPRModulus {
		return nil, &Error{Kind: ErrInvalidCPR, ActualBytes: CPRWidth, Offset: -1}
	}

	evenLatF := float64(evenLat) / CPRModulus
	evenLonF := float64(evenLon) / CPRModulus
	oddLatF := float64(oddLat) / CPRModulus
	oddLonF := float64(oddLon) / CPRModulus

	j := int(math.Floor((59*float64(evenLat)-60*float64(oddLat))/CPRModulus + 0.5))

	evenLatitude := (360.0 / 60.0) * (float64(j) + evenLatF)
	oddLatitude := (360.0 / float64(4*CPRNZ-1)) * (float64(j) + oddLatF)

	nl := cprNL(evenLatitude)
	m := int(math.Floor(evenLonF*float64(nl-1) - oddLonF*float64(nl) + 0.5))

	evenZones := maxInt(nl, 1)
	oddZones := maxInt(nl-1, 1)
	evenZone := mathematicalMod(m, evenZones)
	oddZone := mathematicalMod(m, oddZones)

	evenLongitude := (360.0 / float64(evenZones)) * (float64(evenZone) + evenLonF)
	oddLongitude := (360.0 / float64(oddZones)) * (float64(oddZone) + oddLonF)

	pair := &CPRPair{
		J:    j,
		M:    m,
		NL:   nl,
		Even: Position{Latitude: evenLatitude, Longitude: normalizeLongitude(evenLongitude)},
		Odd:  Position{Latitude: oddLatitude, Longitude: normalizeLongitude(oddLongitude)},
	}
	pair.Selected = pair.Even
	pair.SelectedOdd = false
	return pair, nil
}

// PairPosition validates opposite-parity reports and their optional timestamps,
// decodes the pair, and selects the coordinate belonging to the newer report.
// If timestamps are absent or equal, the odd report is considered newest when
// preferOdd is true; otherwise the even coordinate is selected.
func PairPosition(even, odd *PositionReport, maxGap time.Duration, preferOdd bool) (*CPRPair, error) {
	if even == nil || odd == nil {
		return nil, ErrInvalidCPR
	}
	if even.Odd || !odd.Odd {
		return nil, &Error{Kind: ErrCPRParity, DF: 17, Offset: -1}
	}
	if maxGap <= 0 {
		maxGap = DefaultCPRPairWindow
	}

	pair, err := DecodeCPRPair(even.CPRLatitude, even.CPRLongitude, odd.CPRLatitude, odd.CPRLongitude)
	if err != nil {
		return nil, err
	}

	if !even.Time.IsZero() && !odd.Time.IsZero() {
		gap := even.Time.Sub(odd.Time)
		if gap < 0 {
			gap = -gap
		}
		pair.TimeGap = gap
		if gap > maxGap {
			return nil, &Error{Kind: ErrCPRTimeWindow, ExpectedBytes: int(maxGap / time.Second), ActualBytes: int(gap / time.Second), Offset: -1}
		}

		if odd.Time.After(even.Time) {
			pair.Selected = pair.Odd
			pair.SelectedOdd = true
		} else if even.Time.After(odd.Time) {
			pair.Selected = pair.Even
			pair.SelectedOdd = false
			pair.Reordered = true
		} else {
			pair.SelectedOdd = preferOdd
			if preferOdd {
				pair.Selected = pair.Odd
			} else {
				pair.Selected = pair.Even
			}
		}
	} else {
		pair.SelectedOdd = preferOdd
		if preferOdd {
			pair.Selected = pair.Odd
		}
	}
	return pair, nil
}

// ParseAirbornePosition decodes the TC 9..18 airborne position ME layout.
func ParseAirbornePosition(frame *Frame) (*PositionReport, error) {
	if frame == nil {
		return nil, ErrNilFrame
	}
	if frame.Length != LongFrameBytes || (frame.DF != 17 && frame.DF != 18 && frame.DF != 19) {
		return nil, &Error{Kind: ErrNotAirbornePosition, DF: frame.DF, ExpectedBytes: LongFrameBytes, ActualBytes: frame.Length, Offset: -1}
	}
	me := frame.Data[4 : LongFrameBytes-CRCSize]

	tc, ok := readBits(me, 0, 5)
	if !ok || tc < 9 || tc > 18 {
		return nil, &Error{Kind: ErrNotAirbornePosition, DF: frame.DF, Offset: -1}
	}
	status, _ := readBits(me, 5, 2)
	singleAntenna, _ := readBits(me, 7, 1)
	altitude, _ := readBits(me, 8, 12)
	timeFlag, _ := readBits(me, 20, 1)
	oddFlag, _ := readBits(me, 21, 1)
	latRaw, _ := readBits(me, 22, CPRWidth)
	lonRaw, _ := readBits(me, 39, CPRWidth)

	report := &PositionReport{
		TC:                  uint8(tc),
		SurveillanceStatus:  uint8(status),
		SingleAntenna:       singleAntenna == 1,
		AltitudeRaw:         uint16(altitude),
		QBit:                altitude&0x0010 != 0,
		TimeSynchronization: timeFlag == 1,
		Odd:                 oddFlag == 1,
		CPRLatitude:         uint32(latRaw),
		CPRLongitude:        uint32(lonRaw),
	}
	if report.QBit {
		upper := altitude >> 5
		lower := altitude & 0x000F
		encoded := (upper << 4) | lower
		report.AltitudeFeet = int(25*encoded - 1000)
		report.AltitudeDecoded = true
	}
	return report, nil
}

// DecodeIdentification decodes TC 1..4 callsign and emitter category.
func DecodeIdentification(frame *Frame) (callsign string, category uint8, err error) {
	if frame == nil {
		return "", 0, ErrNilFrame
	}
	if frame.Length != LongFrameBytes || frame.DF != 17 && frame.DF != 18 {
		return "", 0, &Error{Kind: ErrFrameLength, DF: frame.DF, ExpectedBytes: LongFrameBytes, ActualBytes: frame.Length, Offset: -1}
	}
	me := frame.Data[4 : LongFrameBytes-CRCSize]
	tc, ok := readBits(me, 0, 5)
	if !ok || tc < 1 || tc > 4 {
		return "", 0, &Error{Kind: ErrMessageType, DF: frame.DF, Offset: -1}
	}
	categoryValue, _ := readBits(me, 5, 3)
	category = uint8(categoryValue)

	characters := make([]byte, 0, 8)
	for index := 0; index < 8; index++ {
		code, _ := readBits(me, 8+index*6, 6)
		switch {
		case code == 32:
			characters = append(characters, ' ')
		case code >= 1 && code <= 26:
			characters = append(characters, byte('A'+code-1))
		case code >= 48 && code <= 57:
			characters = append(characters, byte('0'+code-48))
		default:
			characters = append(characters, '?')
		}
	}
	return trimSpace(string(characters)), category, nil
}

func readBits(data []byte, start, width int) (uint64, bool) {
	if start < 0 || width <= 0 || width > 64 || start+width > len(data)*8 {
		return 0, false
	}
	var value uint64
	for index := 0; index < width; index++ {
		bitIndex := start + index
		if data[bitIndex/8]&(0x80>>uint(bitIndex%8)) != 0 {
			value |= 1 << uint(width-1-index)
		}
	}
	return value, true
}

func cprNL(latitude float64) int {
	absolute := math.Abs(latitude)
	if absolute >= 87.0 {
		return 1
	}
	const nz = CPRNZ
	const angle = math.Pi / (2.0 * nz)
	zoneConstant := 1.0 - math.Cos(angle)
	cosLatitude := math.Cos(latitude * math.Pi / 180.0)
	argument := 1.0 - zoneConstant/(cosLatitude*cosLatitude)
	if argument > 1.0 {
		argument = 1.0
	}
	if argument < -1.0 {
		argument = -1.0
	}
	zones := (2.0 * math.Pi) / math.Acos(argument)
	nl := int(math.Floor(zones))
	if nl < 1 {
		return 1
	}
	return nl
}

func mathematicalMod(value, modulus int) int {
	result := value % modulus
	if result < 0 {
		result += modulus
	}
	return result
}

func maxInt(left, right int) int {
	if left > right {
		return left
	}
	return right
}

func normalizeLongitude(longitude float64) float64 {
	for longitude >= 180.0 {
		longitude -= 360.0
	}
	for longitude < -180.0 {
		longitude += 360.0
	}
	return longitude
}

func trimSpace(value string) string {
	start := 0
	for start < len(value) && value[start] == ' ' {
		start++
	}
	end := len(value)
	for end > start && value[end-1] == ' ' {
		end--
	}
	return value[start:end]
}
