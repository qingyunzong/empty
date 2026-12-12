package msgpack

import (
	"errors"
	"io"
)

// StreamDecoder 面向半包场景：调用方把任意大小的链路分片通过 Feed 灌入，
// 再用 Next 取出已经完整的顶层事件。单个实例仅供一个 goroutine 使用，
// 多路连接应各自创建独立实例，实例之间不共享任何可变状态。
type StreamDecoder struct {
	buf   []byte
	start int
	err   error
	ended bool
}

// NewStreamDecoder 创建一个初始无缓冲的分块解码器。
func NewStreamDecoder() *StreamDecoder {
	return &StreamDecoder{}
}

// Buffered 返回当前尚未消费的字节数。
func (s *StreamDecoder) Buffered() int { return len(s.buf) - s.start }

// Cap 返回底层缓冲区当前容量，调用方可据此核对 128KiB 工作集上限。
func (s *StreamDecoder) Cap() int { return cap(s.buf) }

// Reset 清空状态，使实例可在新连接上复用。
func (s *StreamDecoder) Reset() {
	s.buf = nil
	s.start = 0
	s.err = nil
	s.ended = false
}

func (s *StreamDecoder) fail(err error) (Value, error) {
	s.err = err
	s.buf = nil
	s.start = 0
	return Value{}, err
}

// Feed 追加一个链路分片。缓冲总量（残留 + 新分片）超过 MaxBuffer 时，
// 返回 ErrFrameTooLarge 并进入不可恢复的错误状态，调用方应当断开该连接。
func (s *StreamDecoder) Feed(chunk []byte) error {
	if s.err != nil {
		return s.err
	}
	s.ended = false
	if s.start > 0 {
		// 压缩已消费前缀，保证容量是“工作集”而非单调增长的历史总量。
		copy(s.buf, s.buf[s.start:])
		s.buf = s.buf[:len(s.buf)-s.start]
		s.start = 0
	}
	need := len(s.buf) + len(chunk)
	if need > MaxBuffer {
		_, err := s.fail(ErrFrameTooLarge)
		return err
	}
	if cap(s.buf) < need {
		newCap := cap(s.buf)
		if newCap == 0 {
			newCap = 64
		}
		for newCap < need {
			newCap *= 2
		}
		if newCap > MaxBuffer {
			newCap = MaxBuffer
		}
		grown := make([]byte, len(s.buf), newCap)
		copy(grown, s.buf)
		s.buf = grown
	}
	s.buf = append(s.buf, chunk...)
	return nil
}

// End 声明对端已经结束发送（通常对应 io.EOF）。此后若仍有未完成帧，
// Next 会把“等待更多字节”升级为与整块 Decode 一致的显式错误；
// 没有残留字节时 Next 返回 io.EOF。
func (s *StreamDecoder) End() {
	s.ended = true
}

// Next 解码并返回一个完整的顶层 MessagePack 事件。
// 数据不足时返回 ErrIncomplete（可重试，不是畸形）；遇到畸形帧返回对应硬错误，
// 此后实例进入粘性错误状态，必须重建或 Reset。
func (s *StreamDecoder) Next() (Value, error) {
	if s.err != nil {
		return Value{}, s.err
	}
	v, n, err := Decode(s.buf[s.start:])
	if err == nil {
		s.start += n
		// 帧已全部消费时主动归零，便于 GC 回收上一帧引用的字节。
		if s.start == len(s.buf) {
			s.buf = nil
			s.start = 0
		}
		return v, nil
	}
	if retryable(err) {
		if s.ended {
			return s.fail(mapEngineError(err))
		}
		return Value{}, ErrIncomplete
	}
	return s.fail(err)
}

// retryable 判断引擎错误在流式上下文中是否只是“数据还没到齐”。
// 流式缓冲的末端不是帧末端，因此长度冲出当前剩余字节只能等待后续分片；
// 真正超限的帧会在 Feed 处被 MaxBuffer 硬拦截。
func retryable(err error) bool {
	return err == ErrTruncated || err == ErrLengthOverflow
}

// Decoder 把 StreamDecoder 包装到任意 io.Reader 上（例如 net.Conn）。
type Decoder struct {
	r   io.Reader
	sd  *StreamDecoder
	tmp [4096]byte
}

// NewDecoder 创建基于 r 的流式解码器，每连接一个实例。
func NewDecoder(r io.Reader) *Decoder {
	return &Decoder{r: r, sd: NewStreamDecoder()}
}

// Next 阻塞读取直到取得一个完整事件。帧边界处 EOF 返回 io.EOF；
// 帧中途 EOF 返回 ErrTruncated；畸形返回对应显式错误，且不会 panic。
func (d *Decoder) Next() (Value, error) {
	for {
		v, err := d.sd.Next()
		if err == nil {
			return v, nil
		}
		if err != ErrIncomplete {
			return Value{}, err
		}
		n, rerr := d.r.Read(d.tmp[:])
		if n > 0 {
			if ferr := d.sd.Feed(d.tmp[:n]); ferr != nil {
				return Value{}, ferr
			}
		}
		if rerr != nil {
			if rerr == io.EOF {
				d.sd.End()
				if d.sd.Buffered() > 0 {
					v, nerr := d.sd.Next()
					if errors.Is(nerr, ErrIncomplete) || errors.Is(nerr, ErrLengthOverflow) {
						return Value{}, ErrTruncated
					}
					return v, nerr
				}
				return Value{}, io.EOF
			}
			return Value{}, rerr
		}
	}
}
