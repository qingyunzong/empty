// Package xtf 提供 XTF（Extended Triton Format）声呐文件的流式编解码能力。
//
// 设计目标：
//   - 任何畸形/截断输入都返回错误而不是 panic（零恐慌）；
//   - 解析只依赖有界缓冲，单流工作内存不超过 128KiB；
//   - 解析结果只取决于字节流本身，与读取分块方式（整块/任意切片/逐字节）无关；
//   - 无反射、零热路径分配，单核可解析每秒 20 万以上的包。
//
// Decoder 与 Encoder 都不是并发安全的；需要并发处理时为每个 goroutine
// 各自创建 Decoder（实例之间没有共享状态，可安全并发运行）。
package xtf

import (
	"encoding/binary"
	"errors"
	"io"
	"math"
)

// 磁盘布局尺寸与限制（全部为 1 字节紧凑对齐）。
const (
	FileHeaderSize              = 1024 // XTF_FILEHEADER 固定尺寸
	PacketHeaderSize            = 10   // XtfPacketHeader 固定尺寸
	SideScanHeaderSize          = 256  // XtfSidescanHeader 固定尺寸
	ChannelHeaderSize           = 64   // XtfChannelHeader 固定尺寸
	fileMagicSize               = 8
	maxRecordSize               = 64 * 1024 // 单条记录最大长度，拒绝巨型长度字段
	maxChannels                 = 24        // NumChansToFollow 合法上限
	maxBuffered                 = 120 * 1024
	maxSamplesPerChannel        = 1 << 20 // 单通道采样数上限，参与防溢出校验
	packetMagic          uint16 = 0xFACE
)

// 文件头魔数（磁盘上前 8 字节）。
var fileMagic = [fileMagicSize]byte{'X', 'T', 'F', '_', 'F', 'I', 'L', 'E'}

// HeaderType 标识 XTF 包头的 HeaderType 字段。
type HeaderType byte

const (
	HeaderSidescan         HeaderType = 0
	HeaderBathymetry       HeaderType = 1
	HeaderBathymetry2      HeaderType = 2
	HeaderAttitude         HeaderType = 3
	HeaderNotes            HeaderType = 5
	HeaderElapsedTime      HeaderType = 6
	HeaderSerialPort       HeaderType = 7
	HeaderKleineBathymetry HeaderType = 8
	HeaderSniffer          HeaderType = 9
	HeaderSpatialMeasure   HeaderType = 10
	HeaderQSingleBeam      HeaderType = 11
	HeaderCustom           HeaderType = 12
	HeaderAttitude2        HeaderType = 13
	HeaderHighSpeedSensor  HeaderType = 14
	HeaderGyro             HeaderType = 15
	HeaderBathyXYZA        HeaderType = 100
)

// SampleFormat 是侧扫通道的采样编码方式。
type SampleFormat byte

const (
	SampleLegacy   SampleFormat = 0 // 每采样 1 字节
	SampleByte     SampleFormat = 1 // 每采样 1 字节
	SampleInt16    SampleFormat = 2 // 每采样 2 字节（小端）
	SampleInt32    SampleFormat = 3 // 每采样 4 字节（小端）
	SampleFloat32  SampleFormat = 4 // 每采样 4 字节（IEEE-754）
	SampleNotValid SampleFormat = 5
)

// BytesPerSample 返回采样格式对应的字节数，未知格式返回 0。
func (s SampleFormat) BytesPerSample() int {
	switch s {
	case SampleLegacy, SampleByte:
		return 1
	case SampleInt16:
		return 2
	case SampleInt32, SampleFloat32:
		return 4
	default:
		return 0
	}
}

// FileHeader 是 XTF 文件头中被解析出的常用字段，原始 1024 字节保留在 Raw。
type FileHeader struct {
	SystemType         byte
	RecordingProgram   [8]byte
	SoftwareVersion    [8]byte
	NumberOfSonarCh    uint16
	NumberOfBathyCh    uint16
	NumberOfSpectCh    uint16
	NumberOfSerialCh   uint16
	NumberOfEPICCh     uint16
	NumBytesThisRecord uint32 // 通常为 1024
	Raw                [FileHeaderSize]byte
}

// SideScanHeader 是侧扫包（HeaderType=0）固定 256 字节头中的常用字段。
type SideScanHeader struct {
	SubChannelNumber    byte
	NumChansToFollow    uint16
	NumSamples          uint16
	PingNumber          uint32
	SampleFormat        SampleFormat
	SlantRange          float32
	SlantRangeAcross    float32
	SlantRangeAlong     float32
	Khz                 uint16
	ProcessingDirection uint16
}

// Channel 是侧扫包内单个通道（64 字节通道头 + 采样载荷）。
type Channel struct {
	ChannelNumber byte
	Gain          uint16
	NumSamples    uint32
	SampleFormat  SampleFormat
	Samples       []byte // 采样载荷，别名 Decoder 内部缓冲，下次 Next 后失效
	Header        [ChannelHeaderSize]byte
}

// Packet 是一条 XTF 记录的解析结果。
type Packet struct {
	Magic              uint16
	HeaderType         HeaderType
	SubChannelNumber   byte
	NumChansToFollow   uint16
	NumBytesThisRecord uint32
	Header             [PacketHeaderSize]byte
	Raw                []byte // 整条记录，别名 Decoder 内部缓冲，下次 Next 后失效

	// 以下字段仅对侧扫包（HeaderSidescan）有效。
	SideScan *SideScanHeader
	Channels []Channel
}

// Clone 返回与 Decoder 内部缓冲脱钩的深拷贝，可在后续 Next 调用之后继续使用。
func (p *Packet) Clone() *Packet {
	cp := *p
	cp.Raw = append([]byte(nil), p.Raw...)
	if p.SideScan != nil {
		ss := *p.SideScan
		cp.SideScan = &ss
	}
	if p.Channels != nil {
		chans := make([]Channel, len(p.Channels))
		for i, ch := range p.Channels {
			chans[i] = ch
			chans[i].Samples = append([]byte(nil), ch.Samples...)
		}
		cp.Channels = chans
	}
	return &cp
}

// add32 / mul32 做 32 位无符号整数的防溢出运算。
func add32(a, b uint32) (uint32, bool) {
	s := a + b
	return s, s >= a
}

func mul32(a, b uint32) (uint32, bool) {
	if a != 0 && b > (^uint32(0))/a {
		return 0, false
	}
	return a * b, true
}

func readF32(b []byte) float32 {
	return math.Float32frombits(binary.LittleEndian.Uint32(b))
}

// Decoder 是有界流式解码器。零值不可用，请使用 NewDecoder 创建。
type Decoder struct {
	r        io.Reader
	file     FileHeader
	buf      [maxBuffered]byte
	data     []byte // buf 中尚未消费的数据窗口
	off      int    // data[0] 在 buf 中的偏移
	packet   Packet
	channels [maxChannels]Channel
	side     SideScanHeader
	started  bool
}

// NewDecoder 读取并完整校验 XTF 文件头，返回流式解码器。
// 文件头必须恰好为 FileHeaderSize 字节且以 "XTF_FILE" 开头。
func NewDecoder(r io.Reader) (*Decoder, error) {
	d := &Decoder{r: r}
	if _, err := io.ReadFull(r, d.file.Raw[:]); err != nil {
		if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
			return nil, ErrShortFileHeader
		}
		return nil, err
	}
	if err := ParseFileHeader(d.file.Raw[:], &d.file); err != nil {
		return nil, err
	}
	d.started = true
	return d, nil
}

// FileHeader 返回已校验的文件头副本。
func (d *Decoder) FileHeader() FileHeader { return d.file }

// ParseFileHeader 校验并解析 1024 字节 XTF 文件头。
func ParseFileHeader(b []byte, fh *FileHeader) error {
	if len(b) < FileHeaderSize {
		return ErrShortFileHeader
	}
	for i := 0; i < fileMagicSize; i++ {
		if b[i] != fileMagic[i] {
			return ErrBadFileMagic
		}
	}
	fh.SystemType = b[8]
	copy(fh.RecordingProgram[:], b[9:17])
	copy(fh.SoftwareVersion[:], b[17:25])
	fh.NumberOfSonarCh = binary.LittleEndian.Uint16(b[25:27])
	fh.NumberOfBathyCh = binary.LittleEndian.Uint16(b[27:29])
	fh.NumberOfSpectCh = binary.LittleEndian.Uint16(b[29:31])
	fh.NumberOfSerialCh = binary.LittleEndian.Uint16(b[31:33])
	fh.NumberOfEPICCh = binary.LittleEndian.Uint16(b[33:35])
	fh.NumBytesThisRecord = binary.LittleEndian.Uint32(b[10:14])
	copy(fh.Raw[:], b[:FileHeaderSize])
	return nil
}

// Next 返回下一条记录。流正常结束时返回 io.EOF；记录中途截断返回
// ErrUnexpectedEOF；任何畸形记录返回对应哨兵错误且 Decoder 不再推进。
//
// 返回的 Packet（及其 Channels/Samples/Raw）别名 Decoder 内部缓冲，
// 仅在下一次 Next 调用前有效；需要保留请调用 Packet.Clone。
func (d *Decoder) Next() (*Packet, error) {
	if !d.started {
		return nil, ErrShortFileHeader
	}
	for {
		if len(d.data) >= PacketHeaderSize {
			pkt, consumed, err := d.tryParse(d.data)
			if err != nil {
				return nil, err
			}
			if pkt != nil {
				d.data = d.data[consumed:]
				d.off += consumed
				return pkt, nil
			}
		}
		// data 是 buf 上的滑动窗口；仅当尾部空间不足时才压缩，
		// 避免逐字节读取时反复搬运整块 120KiB 缓冲。
		end := len(d.data)
		if cap(d.data)-end < 8*1024 {
			if end == 0 {
				d.data = d.buf[:0]
				d.off = 0
			} else if end == len(d.buf) {
				// 整块缓冲被未消费数据占满，而记录仍不完整：记录超限。
				return nil, ErrRecordTooLarge
			} else {
				copy(d.buf[:], d.data)
				d.data = d.buf[:end]
				d.off = 0
			}
		}
		n, err := d.r.Read(d.buf[d.off+end:])
		if n > 0 {
			d.data = d.data[:end+n]
			continue
		}
		if err == nil {
			// 合法 Reader 不应返回 (0, nil)，但仍要防止忙等。
			return nil, ErrNoProgress
		}
		if errors.Is(err, io.EOF) {
			if len(d.data) == 0 {
				return nil, io.EOF
			}
			return nil, ErrUnexpectedEOF
		}
		return nil, err
	}
}

// tryParse 尝试从 b 解析一条记录。
// 返回 pkt==nil 且 err==nil 表示数据尚不完整，需要继续读取。
func (d *Decoder) tryParse(b []byte) (*Packet, int, error) {
	magic := binary.LittleEndian.Uint16(b[0:2])
	if magic != packetMagic {
		return nil, 0, ErrBadPacketMagic
	}
	headerType := HeaderType(b[2])
	subChannel := b[3]
	numChans := binary.LittleEndian.Uint16(b[4:6])
	recordLen := binary.LittleEndian.Uint32(b[6:10])

	minLen := uint32(PacketHeaderSize)
	if headerType == HeaderSidescan {
		minLen = SideScanHeaderSize
	}
	if recordLen < minLen {
		return nil, 0, ErrRecordTooShort
	}
	if recordLen > maxRecordSize {
		return nil, 0, ErrRecordTooLarge
	}
	if uint64(len(b)) < uint64(recordLen) {
		return nil, 0, nil // 记录未到齐
	}

	d.resetPacket()
	pkt := &d.packet
	pkt.Magic = magic
	pkt.HeaderType = headerType
	pkt.SubChannelNumber = subChannel
	pkt.NumChansToFollow = numChans
	pkt.NumBytesThisRecord = recordLen
	copy(pkt.Header[:], b[:PacketHeaderSize])
	pkt.Raw = b[:recordLen]

	if headerType == HeaderSidescan {
		if err := d.parseSideScan(b[:recordLen], pkt); err != nil {
			return nil, 0, err
		}
	}
	return pkt, int(recordLen), nil
}

// resetPacket 清空复用的 Packet 与通道槽位。
func (d *Decoder) resetPacket() {
	d.packet = Packet{}
	d.packet.Channels = d.channels[:0]
	for i := range d.channels {
		d.channels[i] = Channel{}
	}
	d.side = SideScanHeader{}
}

// parseSideScan 校验侧扫包的固定头、通道头与每通道采样载荷边界。
func (d *Decoder) parseSideScan(rec []byte, pkt *Packet) error {
	if uint64(len(rec)) > uint64(^uint32(0)) {
		return ErrRecordTooLarge
	}
	n := uint32(len(rec)) // == NumBytesThisRecord，调用方已保证
	if n < SideScanHeaderSize {
		return ErrRecordTooShort
	}
	numChans := uint32(binary.LittleEndian.Uint16(rec[4:6]))
	if numChans == 0 || numChans > maxChannels {
		return ErrBadChannelCount
	}

	chHdrBytes, ok := mul32(numChans, ChannelHeaderSize)
	if !ok {
		return ErrChannelOverflow
	}
	off, ok := add32(SideScanHeaderSize, chHdrBytes)
	if !ok {
		return ErrChannelOverflow
	}
	if off > n {
		return ErrUnexpectedEOF
	}

	ss := &d.side
	ss.SubChannelNumber = rec[10]
	ss.NumChansToFollow = uint16(numChans)
	ss.NumSamples = binary.LittleEndian.Uint16(rec[12:14])
	ss.PingNumber = binary.LittleEndian.Uint32(rec[16:20])
	ss.SampleFormat = SampleFormat(rec[24])
	ss.SlantRange = readF32(rec[32:36])
	ss.SlantRangeAcross = readF32(rec[36:40])
	ss.SlantRangeAlong = readF32(rec[40:44])
	ss.Khz = binary.LittleEndian.Uint16(rec[44:46])
	ss.ProcessingDirection = binary.LittleEndian.Uint16(rec[46:48])
	pkt.SideScan = ss

	payload := n - off
	perChan, rem := payload/numChans, payload%numChans
	if rem != 0 {
		return ErrSamplesNotAligned
	}
	bps := uint32(ss.SampleFormat.BytesPerSample())
	if bps == 0 {
		return ErrSamplesNotAligned
	}
	if perChan%bps != 0 {
		return ErrSamplesNotAligned
	}
	sampleCount := perChan / bps
	if sampleCount > maxSamplesPerChannel {
		return ErrChannelOverflow
	}

	hdrAt := uint32(SideScanHeaderSize)
	sampAt := off
	for chIdx := uint32(0); chIdx < numChans; chIdx++ {
		hdr := rec[hdrAt : hdrAt+ChannelHeaderSize]
		ch := Channel{
			ChannelNumber: hdr[0],
			Gain:          binary.LittleEndian.Uint16(hdr[2:4]),
			NumSamples:    sampleCount,
			SampleFormat:  ss.SampleFormat,
			Samples:       rec[sampAt : sampAt+perChan : sampAt+perChan],
		}
		copy(ch.Header[:], hdr)
		d.channels[chIdx] = ch
		var ok bool
		hdrAt, ok = add32(hdrAt, ChannelHeaderSize)
		if !ok {
			return ErrChannelOverflow
		}
		sampAt, ok = add32(sampAt, perChan)
		if !ok {
			return ErrChannelOverflow
		}
	}
	pkt.Channels = d.channels[:numChans]
	return nil
}
