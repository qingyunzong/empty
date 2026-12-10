package ouch

// Feed 向解码会话喂入任意长度的连续字节切片（支持半包与粘连）。
// 每解析出一个帧或遇到一次拒绝就同步调用一次 sink；sink 内不得重入 Feed。
// 所有畸形输入都以拒绝事件返回而绝不 panic，且解码器不长期持有 chunk 的底层数组，
// 调用方在 Feed 返回后即可复用输入缓冲。
//
// 不变量：
//   - consumed 仅在字节被真正消费（派发、缓存或丢弃）时累加；
//   - frameStart 始终等于当前 carry 中首字节对应的绝对流偏移；
//   - 因而拒绝位置只取决于字节内容，与喂入分片大小无关。
func (d *Decoder) Feed(chunk []byte, sink func(Event)) {
	if sink == nil {
		sink = func(Event) {}
	}
	if len(chunk) == 0 {
		return
	}

	for len(chunk) > 0 {
		// 排空模式：跨调用确定性地丢弃超大帧残余，结束后落入正常解析。
		if d.drainRemaining > 0 {
			take := d.consumeDrain(len(chunk))
			chunk = chunk[take:]
			if d.drainRemaining > 0 {
				return
			}
			continue
		}

		// carry 为空时，记录新帧首偏移并尽量吸收帧头。
		if len(d.carry) == 0 {
			d.frameStart = d.consumed
		}
		if len(d.carry) < soupHeaderLength {
			take := soupHeaderLength - len(d.carry)
			if take > len(chunk) {
				take = len(chunk)
			}
			d.carry = append(d.carry, chunk[:take]...)
			d.consumed += int64(take)
			chunk = chunk[take:]
			if len(d.carry) < soupHeaderLength {
				return // 帧头尚未到齐且 chunk 已耗尽
			}
		}

		frameLen := int(u16(d.carry[:2]))
		if frameLen == 0 {
			sink(d.rejectEvent(d.frameStart, 0, ErrZeroFrame))
			// 零长度帧没有可信边界，仅丢弃这 2 字节长度字段后继续扫描，
			// 保证后续帧仍可被确定性解析。
			d.carry = d.carry[2:]
			// 若 carry 仍有字节，下一帧首即当前位置；否则下轮循环重设 frameStart。
			if len(d.carry) > 0 {
				d.frameStart += 2
			}
			continue
		}
		total := 2 + frameLen
		if frameLen > d.maxBuf {
			sink(d.rejectEvent(d.frameStart, frameLen, ErrFrameTooLarge))
			// 帧头（2 长度 + 包类型，共 3 字节）已在 carry 中消费，
			// 剩余 frameLen-1 字节载荷登记为确定性排空量。
			consumedHeader := len(d.carry)
			d.carry = d.carry[:0]
			d.drainRemaining = total - consumedHeader
			continue
		}

		need := total - len(d.carry)
		if need > len(chunk) {
			// 半包：复制残余并结束，等待后续 Feed。
			d.ensureCapacity(need)
			d.carry = append(d.carry, chunk...)
			d.consumed += int64(len(chunk))
			chunk = nil
			return
		}
		d.carry = append(d.carry, chunk[:need]...)
		d.consumed += int64(need)
		chunk = chunk[need:]
		d.dispatchAt(d.carry[:total], d.frameStart, sink)
		d.carry = d.carry[:0]
	}
}

// consumeDrain 在当前 chunk 内尽量多地消费排空字节，返回实际消费长度。
func (d *Decoder) consumeDrain(available int) int {
	take := available
	if take > d.drainRemaining {
		take = d.drainRemaining
	}
	d.drainRemaining -= take
	d.consumed += int64(take)
	return take
}

// ensureCapacity 保证 carry 能够容纳额外 extra 字节，且始终不超过 maxBuf。
func (d *Decoder) ensureCapacity(extra int) {
	needed := len(d.carry) + extra
	if cap(d.carry) >= needed {
		return
	}
	grown := make([]byte, len(d.carry), growCapacity(needed, d.maxBuf))
	copy(grown, d.carry)
	d.carry = grown
}

// growCapacity 在不超过上界的前提下选择新的切片容量。
func growCapacity(need, limit int) int {
	capacity := 256
	for capacity < need {
		capacity <<= 1
	}
	if capacity > limit {
		capacity = limit
	}
	return capacity
}

// rejectEvent 构造拒绝事件。
func (d *Decoder) rejectEvent(offset int64, frameLen int, err error) Event {
	return Event{Kind: KindReject, Reject: &Reject{Offset: offset, FrameLength: frameLen, Err: err}}
}
