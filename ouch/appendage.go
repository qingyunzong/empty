package ouch

// maxTagValueLength 限制单个 TagValue 元素 OptionValue 的最大字节数。
// 线格式中 Length 为单字节且计数包含 OptionTag，因此 Value 最长 254。
const maxTagValueLength = 254

// parseAppendage 解析一段恰好等于声明长度的附录字节流。
// maxValueLen 限制单个 TagValue 元素 OptionValue 的最大字节数。
// 校验顺序是确定的（与喂入分片方式无关）：
//  1. 元素 Length 字段必须可读，否则视为截断；
//  2. Length 至少为 1（必须容纳 OptionTag），否则触发长度溢出类非法；
//  3. 按 Length 切出的元素必须完全落在附录边界内，否则截断；
//  4. 标签 0 保留，视为非法；
//  5. 同一报单内标签不得重复。
func parseAppendage(raw []byte, allowed map[uint8]struct{}, maxValueLen int) ([]Extension, error) {
	if len(raw) == 0 {
		return nil, nil
	}
	exts := make([]Extension, 0, 4)
	seen := make(map[uint8]struct{}, 4)
	for pos := 0; pos < len(raw); {
		elementLen := int(raw[pos])
		if elementLen == 0 {
			return nil, ErrAppendageOverflow
		}
		if pos+1+elementLen > len(raw) {
			return nil, ErrAppendageTruncated
		}
		if elementLen-1 > maxValueLen {
			return nil, ErrAppendageOverflow
		}
		tag := raw[pos+1]
		if tag == 0 {
			return nil, ErrAppendageOverflow
		}
		if allowed != nil {
			if _, ok := allowed[tag]; !ok {
				return nil, ErrUnknownMessageType
			}
		}
		if _, dup := seen[tag]; dup {
			return nil, ErrDuplicateTag
		}
		seen[tag] = struct{}{}
		value := make([]byte, elementLen-1)
		copy(value, raw[pos+2:pos+1+elementLen])
		exts = append(exts, Extension{Tag: tag, Value: value})
		pos += 1 + elementLen
	}
	return exts, nil
}

// encodeAppendage 将附录元素序列化为 AppendageLength(2) + TagValue 序列。
// 返回完整尾段；无附录时返回长度为 2、值为 0 的长度字段。
func encodeAppendage(exts []Extension) ([]byte, error) {
	total := 0
	for i := range exts {
		if len(exts[i].Value) > maxTagValueLength {
			return nil, ErrAppendageOverflow
		}
		total += 2 + len(exts[i].Value)
	}
	if total > 0xffff {
		return nil, ErrAppendageOverflow
	}
	out := make([]byte, 2, 2+total)
	putU16(out, uint16(total))
	for i := range exts {
		if exts[i].Tag == 0 {
			return nil, ErrAppendageOverflow
		}
		out = append(out, byte(1+len(exts[i].Value)))
		out = append(out, exts[i].Tag)
		out = append(out, exts[i].Value...)
	}
	return out, nil
}
