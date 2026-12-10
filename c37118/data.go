package c37118

import "fmt"

// Phasor is one phasor sample in raw wire units (no scaling applied).
// For rectangular format Real/Imag hold the components; for polar format
// Real is the magnitude and Imag the angle (in 1e-4 rad for 16-bit format,
// radians for float format).
type Phasor struct {
	Real float64
	Imag float64
}

// DataStation holds one PMU's measurements inside a data frame. Values are
// raw wire numbers: 16-bit channels keep their integer values (as float64,
// which represents them exactly), float channels their float32 values.
// Freq/DFreq follow the same rule (16-bit FREQ is the signed deviation from
// nominal in 1e-3 Hz, DFREQ in 1e-2 Hz/s).
type DataStation struct {
	Stat    uint16
	Format  uint16 // Fmt* bit mask, copied from the station's config
	Phasors []Phasor
	Freq    float64
	DFreq   float64
	Analog  []float64
	Digital []uint16
}

// DataFrame is a decoded data frame. When decoded without a configuration
// frame the payload cannot be interpreted and is kept in Raw.
type DataFrame struct {
	Header
	Stations []DataStation
	Raw      []byte // undecoded payload, set only when no config is known
}

func (d *DataFrame) Type() FrameType { return FrameData }

// stationWireSize computes the exact byte count one station occupies in a
// data frame payload under the given configuration.
func stationWireSize(sc *StationConfig) int {
	sz := 2 // STAT
	ph := 4
	if sc.Format&FmtPhasorFloat != 0 {
		ph = 8
	}
	sz += ph * len(sc.PhasorNames)
	fs := 2
	if sc.Format&FmtFreqFloat != 0 {
		fs = 4
	}
	sz += 2 * fs // FREQ + DFREQ
	as := 2
	if sc.Format&FmtAnalogFloat != 0 {
		as = 4
	}
	sz += as * len(sc.AnalogNames)
	sz += 2 * len(sc.DigUnits)
	return sz
}

func decodeDataFrame(h Header, body []byte, cfg *ConfigFrame) (*DataFrame, error) {
	df := &DataFrame{Header: h}
	if cfg == nil {
		df.Raw = append([]byte(nil), body...)
		return df, nil
	}
	r := cursor{b: body}
	df.Stations = make([]DataStation, 0, len(cfg.Stations))
	for i := range cfg.Stations {
		st, err := decodeDataStation(&r, &cfg.Stations[i])
		if err != nil {
			return nil, fmt.Errorf("station %d: %w", i, err)
		}
		df.Stations = append(df.Stations, st)
	}
	if r.remaining() != 0 {
		return nil, fmt.Errorf("%w: %d trailing byte(s) beyond declared channels",
			ErrChannelConflict, r.remaining())
	}
	return df, nil
}

func decodeDataStation(r *cursor, sc *StationConfig) (DataStation, error) {
	st := DataStation{Format: sc.Format}
	need := stationWireSize(sc)
	if r.remaining() < need {
		return st, fmt.Errorf("%w: station payload needs %d byte(s), %d left",
			ErrChannelConflict, need, r.remaining())
	}
	st.Stat, _ = r.u16()
	st.Phasors = make([]Phasor, len(sc.PhasorNames))
	for i := range st.Phasors {
		if sc.Format&FmtPhasorFloat != 0 {
			a, _ := r.f32()
			b, _ := r.f32()
			st.Phasors[i] = Phasor{Real: float64(a), Imag: float64(b)}
		} else if sc.Format&FmtPhasorPolar != 0 {
			mag, _ := r.u16()
			ang, _ := r.u16()
			st.Phasors[i] = Phasor{Real: float64(mag), Imag: float64(int16(ang))}
		} else {
			re, _ := r.u16()
			im, _ := r.u16()
			st.Phasors[i] = Phasor{Real: float64(int16(re)), Imag: float64(int16(im))}
		}
	}
	if sc.Format&FmtFreqFloat != 0 {
		f, _ := r.f32()
		df, _ := r.f32()
		st.Freq, st.DFreq = float64(f), float64(df)
	} else {
		f, _ := r.u16()
		df, _ := r.u16()
		st.Freq, st.DFreq = float64(int16(f)), float64(int16(df))
	}
	st.Analog = make([]float64, len(sc.AnalogNames))
	for i := range st.Analog {
		if sc.Format&FmtAnalogFloat != 0 {
			v, _ := r.f32()
			st.Analog[i] = float64(v)
		} else {
			v, _ := r.u16()
			st.Analog[i] = float64(int16(v))
		}
	}
	st.Digital = make([]uint16, len(sc.DigUnits))
	for i := range st.Digital {
		st.Digital[i], _ = r.u16()
	}
	return st, nil
}

// MarshalBinary encodes the data frame. Channel counts and formats come from
// each DataStation's Format word and slice lengths, so a frame decoded
// against a config re-encodes byte-exactly.
func (d *DataFrame) MarshalBinary() ([]byte, error) {
	var body []byte
	if d.Stations == nil && d.Raw != nil {
		body = d.Raw
	} else {
		body = make([]byte, 0, 64)
		for i := range d.Stations {
			var err error
			body, err = appendDataStation(body, &d.Stations[i])
			if err != nil {
				return nil, fmt.Errorf("station %d: %w", i, err)
			}
		}
	}
	return marshalFrame(FrameData, &d.Header, body)
}

func appendDataStation(b []byte, st *DataStation) ([]byte, error) {
	f := st.Format
	b = appendU16(b, st.Stat)
	for _, p := range st.Phasors {
		switch {
		case f&FmtPhasorFloat != 0:
			b = appendF32(b, float32(p.Real))
			b = appendF32(b, float32(p.Imag))
		case f&FmtPhasorPolar != 0:
			mag, err := toU16(p.Real)
			if err != nil {
				return nil, err
			}
			ang, err := toI16(p.Imag)
			if err != nil {
				return nil, err
			}
			b = appendU16(b, mag)
			b = appendU16(b, uint16(ang))
		default:
			re, err := toI16(p.Real)
			if err != nil {
				return nil, err
			}
			im, err := toI16(p.Imag)
			if err != nil {
				return nil, err
			}
			b = appendU16(b, uint16(re))
			b = appendU16(b, uint16(im))
		}
	}
	if f&FmtFreqFloat != 0 {
		b = appendF32(b, float32(st.Freq))
		b = appendF32(b, float32(st.DFreq))
	} else {
		fq, err := toI16(st.Freq)
		if err != nil {
			return nil, err
		}
		df, err := toI16(st.DFreq)
		if err != nil {
			return nil, err
		}
		b = appendU16(b, uint16(fq))
		b = appendU16(b, uint16(df))
	}
	for _, a := range st.Analog {
		if f&FmtAnalogFloat != 0 {
			b = appendF32(b, float32(a))
		} else {
			v, err := toI16(a)
			if err != nil {
				return nil, err
			}
			b = appendU16(b, uint16(v))
		}
	}
	for _, w := range st.Digital {
		b = appendU16(b, w)
	}
	return b, nil
}
