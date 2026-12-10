package c37118

import (
	"fmt"
	"strings"
)

// FORMAT word bit masks (configuration frame, per-station FORMAT field).
const (
	FmtPhasorPolar uint16 = 1 << 0 // 0: real+imaginary, 1: magnitude+angle
	FmtPhasorFloat uint16 = 1 << 1 // 0: 16-bit integer, 1: 32-bit float
	FmtAnalogFloat uint16 = 1 << 2
	FmtFreqFloat   uint16 = 1 << 3
)

// StationConfig describes one PMU station block of a configuration frame.
// Slice lengths define the on-wire PHNMR/ANNMR/DGNMR counts; there are
// exactly 16 digital channel names per digital word.
type StationConfig struct {
	Name         string // station name, 16 bytes on the wire (space padded)
	IDCode       uint16
	Format       uint16 // Fmt* bit mask
	PhasorNames  []string
	AnalogNames  []string
	DigitalNames []string
	PhUnits      []uint16 // raw PHUNIT words; bit0: 0=voltage, 1=current
	AnUnits      []uint16 // raw ANUNIT words; bit0: 0=single-point, 1=RMS
	DigUnits     []uint32 // raw DIGUNIT words, one per digital word
	Fnom         uint16   // nominal frequency word; bit0: 0=60 Hz, 1=50 Hz
	CfgCnt       uint16   // configuration change count
}

// NumPhasors returns the declared phasor channel count.
func (s *StationConfig) NumPhasors() int { return len(s.PhasorNames) }

// NumAnalog returns the declared analog channel count.
func (s *StationConfig) NumAnalog() int { return len(s.AnalogNames) }

// NumDigitalWords returns the declared digital word count.
func (s *StationConfig) NumDigitalWords() int { return len(s.DigUnits) }

// ConfigFrame is a decoded configuration frame 1 or 2.
type ConfigFrame struct {
	Header
	Kind     FrameType // FrameConfig1 or FrameConfig2
	Stations []StationConfig
	TimeBase uint32
	DataRate uint16
}

func (c *ConfigFrame) Type() FrameType { return c.Kind }

func trimName(b []byte) string {
	return strings.TrimRight(string(b), " \x00")
}

func appendName(b []byte, s string) []byte {
	var buf [16]byte
	for i := range buf {
		buf[i] = ' '
	}
	copy(buf[:], s)
	return append(b, buf[:]...)
}

func decodeConfigFrame(h Header, kind FrameType, body []byte) (*ConfigFrame, error) {
	trailer := 6 // TIME_BASE + DATA_RATE
	if kind == FrameConfig2 {
		trailer = 8 // plus NUM_PMU
	}
	if len(body) < trailer {
		return nil, fmt.Errorf("c37118: %s payload of %d byte(s) too short for trailer", kind, len(body))
	}
	r := cursor{b: body}
	cf := &ConfigFrame{Header: h, Kind: kind}
	for r.remaining() > trailer {
		st, err := parseStationConfig(&r)
		if err != nil {
			return nil, fmt.Errorf("station %d: %w", len(cf.Stations), err)
		}
		cf.Stations = append(cf.Stations, st)
	}
	if r.remaining() != trailer {
		return nil, fmt.Errorf("%w: %d undelimited byte(s) before config trailer",
			ErrChannelConflict, r.remaining())
	}
	cf.TimeBase, _ = r.u32()
	numPMU := uint16(1)
	if kind == FrameConfig2 {
		numPMU, _ = r.u16()
	}
	cf.DataRate, _ = r.u16()
	if int(numPMU) != len(cf.Stations) {
		return nil, fmt.Errorf("%w: NUM_PMU=%d but %d station block(s) present",
			ErrChannelConflict, numPMU, len(cf.Stations))
	}
	if kind == FrameConfig1 && len(cf.Stations) != 1 {
		return nil, fmt.Errorf("%w: config-1 frame holds %d station blocks, want exactly 1",
			ErrChannelConflict, len(cf.Stations))
	}
	return cf, nil
}

func parseStationConfig(r *cursor) (StationConfig, error) {
	var st StationConfig
	raw, err := r.bytes(16)
	if err != nil {
		return st, fmt.Errorf("station name: %w", err)
	}
	st.Name = trimName(raw)
	if st.IDCode, err = r.u16(); err != nil {
		return st, err
	}
	if st.Format, err = r.u16(); err != nil {
		return st, err
	}
	ph, err := r.u16()
	if err != nil {
		return st, err
	}
	an, err := r.u16()
	if err != nil {
		return st, err
	}
	dg, err := r.u16()
	if err != nil {
		return st, err
	}
	// Validate declared channel counts against the remaining payload before
	// allocating anything, so inflated counts cannot trigger large
	// preallocations or out-of-range slicing.
	nNames := int(ph) + int(an) + 16*int(dg)
	if r.remaining() < nNames*16 {
		return st, fmt.Errorf("%w: PHNMR=%d ANNMR=%d DGNMR=%d need %d name byte(s), %d left",
			ErrChannelConflict, ph, an, dg, nNames*16, r.remaining())
	}
	st.PhasorNames = make([]string, 0, ph)
	for i := 0; i < int(ph); i++ {
		raw, _ = r.bytes(16)
		st.PhasorNames = append(st.PhasorNames, trimName(raw))
	}
	st.AnalogNames = make([]string, 0, an)
	for i := 0; i < int(an); i++ {
		raw, _ = r.bytes(16)
		st.AnalogNames = append(st.AnalogNames, trimName(raw))
	}
	st.DigitalNames = make([]string, 0, 16*int(dg))
	for i := 0; i < 16*int(dg); i++ {
		raw, _ = r.bytes(16)
		st.DigitalNames = append(st.DigitalNames, trimName(raw))
	}
	unitBytes := int(ph)*2 + int(an)*2 + int(dg)*4 + 4 // units + FNOM + CFGCNT
	if r.remaining() < unitBytes {
		return st, fmt.Errorf("%w: unit/fnom block needs %d byte(s), %d left",
			ErrChannelConflict, unitBytes, r.remaining())
	}
	st.PhUnits = make([]uint16, 0, ph)
	for i := 0; i < int(ph); i++ {
		u, _ := r.u16()
		st.PhUnits = append(st.PhUnits, u)
	}
	st.AnUnits = make([]uint16, 0, an)
	for i := 0; i < int(an); i++ {
		u, _ := r.u16()
		st.AnUnits = append(st.AnUnits, u)
	}
	st.DigUnits = make([]uint32, 0, dg)
	for i := 0; i < int(dg); i++ {
		u, _ := r.u32()
		st.DigUnits = append(st.DigUnits, u)
	}
	st.Fnom, _ = r.u16()
	st.CfgCnt, _ = r.u16()
	return st, nil
}

// MarshalBinary encodes the configuration frame. Names are truncated or
// space-padded to 16 bytes.
func (c *ConfigFrame) MarshalBinary() ([]byte, error) {
	kind := c.Kind
	if kind != FrameConfig1 && kind != FrameConfig2 {
		kind = FrameConfig2
	}
	if kind == FrameConfig1 && len(c.Stations) != 1 {
		return nil, fmt.Errorf("c37118: config-1 frame requires exactly 1 station, have %d", len(c.Stations))
	}
	if len(c.Stations) > 0xFFFF {
		return nil, fmt.Errorf("c37118: %d stations exceed NUM_PMU range", len(c.Stations))
	}
	body := make([]byte, 0, 128)
	for i := range c.Stations {
		st := &c.Stations[i]
		if len(st.PhasorNames) != len(st.PhUnits) ||
			len(st.AnalogNames) != len(st.AnUnits) ||
			len(st.DigitalNames) != 16*len(st.DigUnits) {
			return nil, fmt.Errorf("c37118: station %d channel name/unit count mismatch", i)
		}
		if len(st.PhasorNames) > 0xFFFF || len(st.AnalogNames) > 0xFFFF || len(st.DigUnits) > 0xFFFF {
			return nil, fmt.Errorf("c37118: station %d channel count exceeds 16-bit range", i)
		}
		body = appendName(body, st.Name)
		body = appendU16(body, st.IDCode)
		body = appendU16(body, st.Format)
		body = appendU16(body, uint16(len(st.PhasorNames)))
		body = appendU16(body, uint16(len(st.AnalogNames)))
		body = appendU16(body, uint16(len(st.DigUnits)))
		for _, n := range st.PhasorNames {
			body = appendName(body, n)
		}
		for _, n := range st.AnalogNames {
			body = appendName(body, n)
		}
		for _, n := range st.DigitalNames {
			body = appendName(body, n)
		}
		for _, u := range st.PhUnits {
			body = appendU16(body, u)
		}
		for _, u := range st.AnUnits {
			body = appendU16(body, u)
		}
		for _, u := range st.DigUnits {
			body = appendU32(body, u)
		}
		body = appendU16(body, st.Fnom)
		body = appendU16(body, st.CfgCnt)
	}
	body = appendU32(body, c.TimeBase)
	if kind == FrameConfig2 {
		body = appendU16(body, uint16(len(c.Stations)))
	}
	body = appendU16(body, c.DataRate)
	return marshalFrame(kind, &c.Header, body)
}
