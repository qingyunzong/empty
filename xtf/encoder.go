package xtf

import (
	"encoding/binary"
	"io"
	"math"
)

// Encoder 以紧凑（1 字节对齐）布局流式写出 XTF 文件。
type Encoder struct {
	w       io.Writer
	started bool
}

// NewEncoder 创建编码器并立即写出一个合法的 1024 字节文件头。
func NewEncoder(w io.Writer, fh FileHeader) (*Encoder, error) {
	e := &Encoder{w: w}
	if err := e.WriteFileHeader(fh); err != nil {
		return nil, err
	}
	return e, nil
}

// WriteFileHeader 单独写出文件头（NewEncoder 已自动调用，一般无需直接使用）。
func (e *Encoder) WriteFileHeader(fh FileHeader) error {
	var raw [FileHeaderSize]byte
	copy(raw[0:fileMagicSize], fileMagic[:])
	raw[8] = fh.SystemType
	copy(raw[9:17], fh.RecordingProgram[:])
	copy(raw[17:25], fh.SoftwareVersion[:])
	binary.LittleEndian.PutUint16(raw[25:27], fh.NumberOfSonarCh)
	binary.LittleEndian.PutUint16(raw[27:29], fh.NumberOfBathyCh)
	binary.LittleEndian.PutUint16(raw[29:31], fh.NumberOfSpectCh)
	binary.LittleEndian.PutUint16(raw[31:33], fh.NumberOfSerialCh)
	binary.LittleEndian.PutUint16(raw[33:35], fh.NumberOfEPICCh)
	binary.LittleEndian.PutUint32(raw[10:14], FileHeaderSize)
	if _, err := e.w.Write(raw[:]); err != nil {
		return err
	}
	e.started = true
	return nil
}

// WriteSideScan 编码一个侧扫包：256 字节固定头 + 每通道 64 字节通道头 + 采样载荷。
// 所有通道必须使用同一种采样格式，且采样字节数必须与格式对齐。
func (e *Encoder) WriteSideScan(h SideScanHeader, chans []ChannelData) error {
	if !e.started {
		return ErrShortFileHeader
	}
	nc := uint32(len(chans))
	if nc == 0 || nc > maxChannels {
		return ErrBadChannelCount
	}
	bps := uint32(h.SampleFormat.BytesPerSample())
	if bps == 0 {
		return ErrSamplesNotAligned
	}

	var payload uint32
	for i := range chans {
		sb := uint32(len(chans[i].Samples))
		if sb%bps != 0 {
			return ErrSamplesNotAligned
		}
		samples := sb / bps
		if samples > maxSamplesPerChannel {
			return ErrChannelOverflow
		}
		v, ok := mul32(samples, bps)
		if !ok {
			return ErrChannelOverflow
		}
		payload, ok = add32(payload, v)
		if !ok {
			return ErrChannelOverflow
		}
	}
	chHdr, ok := mul32(nc, ChannelHeaderSize)
	if !ok {
		return ErrChannelOverflow
	}
	recordLen, ok := add32(SideScanHeaderSize, chHdr)
	if !ok {
		return ErrChannelOverflow
	}
	recordLen, ok = add32(recordLen, payload)
	if !ok || recordLen > maxRecordSize {
		if !ok {
			return ErrChannelOverflow
		}
		return ErrRecordTooLarge
	}

	var hdr [SideScanHeaderSize]byte
	// 公共 XtfPacketHeader（前 10 字节）。
	binary.LittleEndian.PutUint16(hdr[0:2], packetMagic)
	hdr[2] = byte(HeaderSidescan)
	hdr[3] = h.SubChannelNumber
	binary.LittleEndian.PutUint16(hdr[4:6], uint16(nc))
	binary.LittleEndian.PutUint32(hdr[6:10], recordLen)
	// XtfSidescanHeader 扩展字段。
	hdr[10] = h.SubChannelNumber
	binary.LittleEndian.PutUint16(hdr[12:14], h.NumSamples)
	binary.LittleEndian.PutUint32(hdr[16:20], h.PingNumber)
	hdr[24] = byte(h.SampleFormat)
	binary.LittleEndian.PutUint32(hdr[32:36], math.Float32bits(h.SlantRange))
	binary.LittleEndian.PutUint32(hdr[36:40], math.Float32bits(h.SlantRangeAcross))
	binary.LittleEndian.PutUint32(hdr[40:44], math.Float32bits(h.SlantRangeAlong))
	binary.LittleEndian.PutUint16(hdr[44:46], h.Khz)
	binary.LittleEndian.PutUint16(hdr[46:48], h.ProcessingDirection)
	if _, err := e.w.Write(hdr[:]); err != nil {
		return err
	}

	for i := range chans {
		var ch [ChannelHeaderSize]byte
		ch[0] = chans[i].ChannelNumber
		binary.LittleEndian.PutUint16(ch[2:4], chans[i].Gain)
		if _, err := e.w.Write(ch[:]); err != nil {
			return err
		}
	}
	for i := range chans {
		if _, err := e.w.Write(chans[i].Samples); err != nil {
			return err
		}
	}
	return nil
}

// WritePacket 写出一条通用（非侧扫）记录，body 为 10 字节包头之后的载荷。
func (e *Encoder) WritePacket(ht HeaderType, sub byte, body []byte) error {
	if !e.started {
		return ErrShortFileHeader
	}
	recordLen, ok := add32(PacketHeaderSize, uint32(len(body)))
	if !ok || recordLen > maxRecordSize {
		if !ok {
			return ErrChannelOverflow
		}
		return ErrRecordTooLarge
	}
	var hdr [PacketHeaderSize]byte
	binary.LittleEndian.PutUint16(hdr[0:2], packetMagic)
	hdr[2] = byte(ht)
	hdr[3] = sub
	binary.LittleEndian.PutUint16(hdr[4:6], 0)
	binary.LittleEndian.PutUint32(hdr[6:10], recordLen)
	if _, err := e.w.Write(hdr[:]); err != nil {
		return err
	}
	if len(body) > 0 {
		if _, err := e.w.Write(body); err != nil {
			return err
		}
	}
	return nil
}

// ChannelData 是编码侧扫包时单个通道的输入。
type ChannelData struct {
	ChannelNumber byte
	Gain          uint16
	Samples       []byte
}
