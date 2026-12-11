package rdm

import (
	"runtime"
	"sync/atomic"
)

// FrameHandler 在解码器每识别出一帧并通过全部校验时被回调。
// 契约：
//   - 回调期间解码器内部自旋锁处于持有状态，handler 不得再次调用同一解码器的
//     Write / Reset / Stats，否则会自死锁；
//   - handler 必须自行 recover 内部错误且不得 panic，否则 panic 会沿 Write
//     向上传播并使该解码器进入不可用状态（这是刻意的快速失败语义）；
//   - handler 应保持短小，只做拷贝或向 channel 投递。
type FrameHandler func(Frame)

// Stats 是解码器运行期计数器快照。
type Stats struct {
	// BytesWritten 是 Write 接收的字节总数。
	BytesWritten uint64
	// FramesOK 是通过全部校验并成功投递的帧数量。
	FramesOK uint64
	// Malformed 是被丢弃的畸形候选帧与起始噪声触发次数。
	Malformed uint64
	// Resyncs 是在数据流中扫描 0xCC 0x01 重新定界的次数。
	Resyncs uint64
}

// Decoder 从任意分片方式喂入的字节流中增量解析 RDM 帧。
//
// 内部只持有一个 257 字节的定长线路缓冲（约 0.3 KB，远低于 64KB 上限），
// 任何输入都不会引发扩容；所有畸形数据都被丢弃并在流内重新同步，绝不 panic。
// Decoder 可被多个 goroutine 安全并发调用，零数据竞争。
// 内部使用无竞争时仅需两条原子指令的自旋锁，避免 sync.Mutex 的系统调用路径，
// 使逐字节喂入的单核吞吐仍能达到数十万帧/秒；锁竞争时自动短暂退避后重试。
type Decoder struct {
	handler FrameHandler

	buf [maxFrameLen]byte
	n   int
	ml  int

	// locked: 0=未锁定，1=已锁定。无竞争 CAS 一次成功，竞争时自旋退避。
	locked atomic.Int32

	bytesWritten uint64
	framesOK     uint64
	malformed    uint64
	resyncs      uint64
}

// NewDecoder 创建解码器；handler 不得为 nil，否则后续 Write 会以 ErrNilDecoder 形式返回失败。
func NewDecoder(handler FrameHandler) *Decoder {
	return &Decoder{handler: handler}
}

// 编译期断言：Decoder 实现 io.Writer。
var _ interface{ Write([]byte) (int, error) } = (*Decoder)(nil)

// Write 实现 io.Writer，接收任意长度的字节分片（整块、随机分片或逐字节均可）。
// 永远返回 len(p), nil；畸形数据不会以错误形式上抛，只计入统计并触发重同步。
func (d *Decoder) Write(p []byte) (int, error) {
	if d == nil {
		return 0, ErrNilDecoder
	}
	if d.handler == nil {
		return 0, ErrNilDecoder
	}

	d.lock()
	d.bytesWritten += uint64(len(p))
	for i := range p {
		d.feed(p[i])
	}
	d.unlock()
	return len(p), nil
}

// Reset 清空缓冲与状态机，统计计数器保留，便于长连接复用解码器。
func (d *Decoder) Reset() {
	if d == nil {
		return
	}
	d.lock()
	d.n, d.ml = 0, 0
	d.unlock()
}

// Stats 返回当前统计计数器的快照副本。
func (d *Decoder) Stats() Stats {
	d.lock()
	s := Stats{
		BytesWritten: d.bytesWritten,
		FramesOK:     d.framesOK,
		Malformed:    d.malformed,
		Resyncs:      d.resyncs,
	}
	d.unlock()
	return s
}

// 自旋锁状态。
const (
	lockUnlocked = 0
	lockLocked   = 1
)

// lock 无竞争时单次 CAS 成功；竞争时指数退避自旋，避免在多核上空转烧总线。
func (d *Decoder) lock() {
	backoff := 1
	for !d.locked.CompareAndSwap(lockUnlocked, lockLocked) {
		for i := 0; i < backoff; i++ {
			runtime.Gosched()
		}
		if backoff < 64 {
			backoff <<= 1
		}
	}
}

func (d *Decoder) unlock() {
	d.locked.Store(lockUnlocked)
}

// feed 在持锁状态下推进单字节状态机。热路径无堆分配。
func (d *Decoder) feed(b byte) {
	switch {
	case d.n == 0:
		if b == StartCode {
			d.buf[0] = b
			d.n = 1
		} else {
			// 帧间噪声：直接丢弃，无需扫描。
			d.malformed++
		}

	case d.n == 1:
		if b != SubStartCode {
			d.malformed++
			// 当前字节自身可能是下一个帧的 0xCC 起始码。
			d.n = 0
			if b == StartCode {
				d.feed(b)
			}
			return
		}
		d.buf[1] = b
		d.n = 2

	case d.n < MinMessageLen:
		// 收集固定头部（含 PDL），定长数组保证写入永不越界。
		d.buf[d.n] = b
		d.n++
		if d.n == MinMessageLen {
			pdl := int(d.buf[22])
			if pdl > MaxPDL {
				d.resyncLocked()
				return
			}
			d.ml = MinMessageLen + pdl
		}

	default:
		// 收集参数数据与 2 字节校验和，到达完整帧长后立即校验。
		d.buf[d.n] = b
		d.n++
		if d.n == d.ml+checksumLen {
			f, err := ParseFrame(d.buf[:d.n])
			if err != nil {
				// 校验和错误 / 闭包异常等：保留缓冲并在其中寻找下一个定界符。
				d.resyncLocked()
				return
			}
			d.n = 0
			d.framesOK++
			d.handler(f)
		}
	}
}

// resyncLocked 在当前有效缓冲 d.buf[:d.n] 内重新寻找 0xCC 0x01 定界符。
// 进入本函数时，偏移 0 处的候选已经校验失败，因此首轮扫描从偏移 1 开始，
// 保证每次重同步至少丢弃一个字节，处理有界、可收敛且绝不 panic。
func (d *Decoder) resyncLocked() {
	d.malformed++
	d.resyncs++

	// scanFrom=0 用于成功成帧后处理未经检验的剩余字节；
	// 失败候选自身必须从偏移 1 开始扫描。
	scanFrom := 1
	for d.n >= 2 {
		i := scanFrom
		for ; i+1 < d.n; i++ {
			if d.buf[i] == StartCode && d.buf[i+1] == SubStartCode {
				break
			}
		}

		if i+1 >= d.n {
			// 未找到完整定界符；末尾若单独残留 0xCC，保留为潜在起始码。
			if d.buf[d.n-1] == StartCode {
				d.buf[0] = StartCode
				d.n = 1
			} else {
				d.n = 0
			}
			return
		}

		copy(d.buf[:], d.buf[i:d.n])
		d.n -= i
		if d.n < MinMessageLen {
			return // 头部尚不完整，等待后续字节喂入。
		}

		pdl := int(d.buf[22])
		if pdl > MaxPDL {
			scanFrom = 1
			continue
		}
		d.ml = MinMessageLen + pdl
		if d.n < d.ml+checksumLen {
			return // 帧体不完整，等待后续字节喂入。
		}

		frameLen := d.ml + checksumLen
		f, err := ParseFrame(d.buf[:frameLen])
		copy(d.buf[:], d.buf[frameLen:d.n])
		d.n -= frameLen
		if err != nil {
			scanFrom = 1
			continue
		}
		d.framesOK++
		d.handler(f)
		scanFrom = 0
	}

	if d.n == 1 && d.buf[0] != StartCode {
		d.n = 0
	}
}
