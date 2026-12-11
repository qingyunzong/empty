package policystore

import (
	"bufio"
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
)

// WAL 记录格式：
//
//	[u32 payloadLen][u32 crc32(payload)][payload]
//
// payload 首字节为操作码，其余为长度前缀的字段。进程被强杀时
// 末尾可能留下半条记录，恢复时校验长度与 CRC，在第一个损坏
// 点截断，保证磁盘状态永远可加载。
const (
	opSetRule byte = 1
	opRevoke  byte = 2
	opMove    byte = 3
)

const walHeaderLen = 8 // len + crc

// walEncoder 将一条变更编码为完整 WAL 记录（含 8 字节头），
// 使每次追加只需一次 write(2)。
type walEncoder struct {
	buf []byte
}

func (e *walEncoder) reset(op byte) {
	if cap(e.buf) < walHeaderLen+1 {
		e.buf = make([]byte, 0, 64)
	}
	e.buf = e.buf[:walHeaderLen] // 头部占位，seal 时回填
	e.buf = append(e.buf, op)
}

func (e *walEncoder) str(s string) {
	var tmp [binary.MaxVarintLen64]byte
	n := binary.PutUvarint(tmp[:], uint64(len(s)))
	e.buf = append(e.buf, tmp[:n]...)
	e.buf = append(e.buf, s...)
}

func (e *walEncoder) u8(v uint8) {
	e.buf = append(e.buf, v)
}

func (e *walEncoder) u64(v uint64) {
	var tmp [8]byte
	binary.LittleEndian.PutUint64(tmp[:], v)
	e.buf = append(e.buf, tmp[:]...)
}

// seal 回填长度与 CRC，返回完整记录。
func (e *walEncoder) seal() []byte {
	payload := e.buf[walHeaderLen:]
	binary.LittleEndian.PutUint32(e.buf[0:4], uint32(len(payload)))
	binary.LittleEndian.PutUint32(e.buf[4:8], crc32.ChecksumIEEE(payload))
	return e.buf
}

// wal 是追加式预写日志。写入不经用户态缓冲，直接 write(2)
// 进入内核页缓存：进程崩溃（kill -9）不丢已返回的数据；
// 如需抵御整机掉电，可调用 Sync 强制 fsync。
type wal struct {
	f   *os.File
	off int64 // 当前文件逻辑末尾（已校验）
	enc walEncoder
}

func walPath(dir string) string { return filepath.Join(dir, "wal.log") }

// openWAL 打开（不存在则创建）日志文件，并重放所有完整记录。
// 遇到撕裂/损坏的尾部时在最后一个完好记录处截断。
func openWAL(dir string, replay func(payload []byte) error) (*wal, error) {
	path := walPath(dir)
	f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE, 0o644)
	if err != nil {
		return nil, err
	}
	w := &wal{f: f}
	good, err := w.replayAndFindTail(replay)
	if err != nil {
		f.Close()
		return nil, err
	}
	if err := f.Truncate(good); err != nil {
		f.Close()
		return nil, fmt.Errorf("policystore: truncate torn wal: %w", err)
	}
	if _, err := f.Seek(good, io.SeekStart); err != nil {
		f.Close()
		return nil, err
	}
	w.off = good
	return w, nil
}

// replayAndFindTail 顺序扫描日志，对每条完好记录调用 replay，
// 返回最后一个完好记录的结束偏移。
func (w *wal) replayAndFindTail(replay func(payload []byte) error) (int64, error) {
	if _, err := w.f.Seek(0, io.SeekStart); err != nil {
		return 0, err
	}
	r := bufio.NewReaderSize(w.f, 1<<20)
	var off int64
	var hdr [walHeaderLen]byte
	for {
		if _, err := io.ReadFull(r, hdr[:]); err != nil {
			if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
				return off, nil // 干净结尾或半条头：截断。
			}
			return 0, err
		}
		length := binary.LittleEndian.Uint32(hdr[0:4])
		crc := binary.LittleEndian.Uint32(hdr[4:8])
		if length == 0 || length > 64<<20 {
			return off, nil // 头部损坏：从此截断。
		}
		payload := make([]byte, length)
		if _, err := io.ReadFull(r, payload); err != nil {
			return off, nil // 半条记录：截断。
		}
		if crc32.ChecksumIEEE(payload) != crc {
			return off, nil // CRC 不匹配：截断。
		}
		if err := replay(payload); err != nil {
			return 0, fmt.Errorf("policystore: wal replay at %d: %w", off, err)
		}
		off += walHeaderLen + int64(length)
	}
}

// append 以单次 write(2) 写入一条完整记录。
// 调用方须持有 Store 写锁。
func (w *wal) append(record []byte) error {
	if _, err := w.f.Write(record); err != nil {
		return err
	}
	w.off += int64(len(record))
	return nil
}

// encodeSetRule 编码一条规则变更记录。
func (w *wal) encodeSetRule(path string, r Rule) []byte {
	w.enc.reset(opSetRule)
	w.enc.str(path)
	w.enc.str(r.Principal)
	w.enc.u8(uint8(r.Effect))
	w.enc.u64(r.Version)
	return w.enc.seal()
}

func (w *wal) encodeRevoke(path, principal string, version uint64) []byte {
	w.enc.reset(opRevoke)
	w.enc.str(path)
	w.enc.str(principal)
	w.enc.u64(version)
	return w.enc.seal()
}

func (w *wal) encodeMove(srcPath, dstParentPath string) []byte {
	w.enc.reset(opMove)
	w.enc.str(srcPath)
	w.enc.str(dstParentPath)
	return w.enc.seal()
}

// sync 强制落盘（fsync）。
func (w *wal) sync() error { return w.f.Sync() }

func (w *wal) close() error { return w.f.Close() }

// reset 在快照完成后截断日志。
func (w *wal) reset() error {
	if err := w.f.Truncate(0); err != nil {
		return err
	}
	if _, err := w.f.Seek(0, io.SeekStart); err != nil {
		return err
	}
	w.off = 0
	return w.f.Sync()
}

// walDecoder 解码一条 WAL payload。
type walDecoder struct {
	buf []byte
	pos int
}

func (d *walDecoder) str() (string, error) {
	n, sz := binary.Uvarint(d.buf[d.pos:])
	if sz <= 0 {
		return "", errors.New("policystore: bad string length in wal")
	}
	d.pos += sz
	if uint64(len(d.buf)-d.pos) < n {
		return "", errors.New("policystore: truncated string in wal")
	}
	s := string(d.buf[d.pos : d.pos+int(n)])
	d.pos += int(n)
	return s, nil
}

func (d *walDecoder) u8() (uint8, error) {
	if d.pos >= len(d.buf) {
		return 0, errors.New("policystore: truncated wal record")
	}
	v := d.buf[d.pos]
	d.pos++
	return v, nil
}

func (d *walDecoder) u64() (uint64, error) {
	if len(d.buf)-d.pos < 8 {
		return 0, errors.New("policystore: truncated wal record")
	}
	v := binary.LittleEndian.Uint64(d.buf[d.pos:])
	d.pos += 8
	return v, nil
}
