package ouch

// parseMessage 在已知方向上解析一整条 OUCH 载荷（不含 Soup 外层）。
// 整个过程只做边界检查、不进行任何越界下标访问，任何非法输入都返回错误。
func parseMessage(side Direction, payload []byte, allowedTags map[uint8]struct{}, maxValueLen int) (Message, error) {
	if len(payload) == 0 {
		return nil, ErrPayloadTooShort
	}
	factory, ok := registryFor(side)[payload[0]]
	if !ok {
		return nil, ErrUnknownMessageType
	}
	msg := factory()
	base := msg.baseSize()
	if len(payload) < base {
		return nil, ErrPayloadTooShort
	}
	msg.decodeFixed(payload[:base])

	rest := payload[base:]
	mode := msg.appendageMode()
	switch mode {
	case appNone:
		if len(rest) != 0 {
			return nil, ErrAppendageLengthMismatch
		}
	case appOptional:
		if len(rest) == 0 {
			return msg, nil
		}
		if len(rest) < 2 {
			return nil, ErrAppendageMissing
		}
		if err := decodeTail(msg, rest, allowedTags, maxValueLen); err != nil {
			return nil, err
		}
	case appRequired:
		if len(rest) < 2 {
			return nil, ErrAppendageMissing
		}
		if err := decodeTail(msg, rest, allowedTags, maxValueLen); err != nil {
			return nil, err
		}
	}
	return msg, nil
}

// decodeTail 解析 “AppendageLength(2) + Optional Appendage” 尾段，
// 并将结果写入消息内嵌的 ExtBlock。
func decodeTail(msg Message, rest []byte, allowedTags map[uint8]struct{}, maxValueLen int) error {
	declared := int(u16(rest[:2]))
	raw := rest[2:]
	if declared != len(raw) {
		return ErrAppendageLengthMismatch
	}
	exts, err := parseAppendage(raw, allowedTags, maxValueLen)
	if err != nil {
		return err
	}
	msg.appendage().Extensions = exts
	return nil
}

// MarshalPayload 编码单条 OUCH 报文（不含 Soup 外层）。
// 对于必选附录类型，始终输出 AppendageLength；对于可选类型，
// 无附录时仍显式输出零长度字段，保证编解码对称、边界确定。
func MarshalPayload(msg Message) ([]byte, error) {
	if msg == nil {
		return nil, ErrInvalidField
	}
	out := msg.encodeFixed(nil)
	tail, err := encodeAppendage(msg.appendage().Extensions)
	if err != nil {
		return nil, err
	}
	if msg.appendageMode() == appNone && len(msg.appendage().Extensions) != 0 {
		return nil, ErrInvalidField
	}
	if msg.appendageMode() != appNone {
		out = append(out, tail...)
	}
	if len(out) > 0xffff-1 {
		return nil, ErrPayloadTooLarge
	}
	return out, nil
}
