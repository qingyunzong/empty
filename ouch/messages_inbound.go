package ouch

// 入站（客户端 -> 交易所）OUCH 5.0 报文。
// 所有定长偏移均与 OUCH 5.0 Order Entry Specification 的字段表一致。

// EnterOrder 对应类型码 'O'，定长基准 34 字节，附录长度字段位于偏移 34。
// 规范允许省略附录；省略时整条载荷恰为 34 字节。
type EnterOrder struct {
	UserRefNum     uint32  // 偏移 1，长度 4
	Side           byte    // 偏移 5，长度 1
	Quantity       uint32  // 偏移 6，长度 4
	Symbol         [8]byte // 偏移 10，长度 8
	Price          uint64  // 偏移 18，长度 8
	TimeInForce    byte    // 偏移 26，长度 1
	Display        byte    // 偏移 27，长度 1
	Capacity       byte    // 偏移 28，长度 1
	ISOEligibility byte    // 偏移 29，长度 1
	MinQuantity    uint32  // 偏移 30，长度 4
	ExtBlock
}

func (m *EnterOrder) MsgType() byte                { return MsgEnterOrder }
func (m *EnterOrder) baseSize() int                { return 34 }
func (m *EnterOrder) appendageMode() appendageMode { return appOptional }
func (m *EnterOrder) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *EnterOrder) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 34)...)
	p := b[off:]
	p[0] = MsgEnterOrder
	putU32(p[1:], m.UserRefNum)
	p[5] = m.Side
	putU32(p[6:], m.Quantity)
	copy(p[10:18], m.Symbol[:])
	putU64(p[18:], m.Price)
	p[26] = m.TimeInForce
	p[27] = m.Display
	p[28] = m.Capacity
	p[29] = m.ISOEligibility
	putU32(p[30:], m.MinQuantity)
	return b
}

func (m *EnterOrder) decodeFixed(p []byte) {
	m.UserRefNum = u32(p[1:])
	m.Side = p[5]
	m.Quantity = u32(p[6:])
	copy(m.Symbol[:], p[10:18])
	m.Price = u64(p[18:])
	m.TimeInForce = p[26]
	m.Display = p[27]
	m.Capacity = p[28]
	m.ISOEligibility = p[29]
	m.MinQuantity = u32(p[30:])
}

// ReplaceOrder 对应类型码 'U'，定长基准 45 字节，附录长度字段位于偏移 45。
// 偏移 33 到 41 的 9 字节为规范保留/厂商扩展区，以不透明方式原样保留以保证往返一致。
type ReplaceOrder struct {
	ExistingUserRefNum    uint32   // 偏移 1，长度 4
	ReplacementUserRefNum uint32   // 偏移 5，长度 4
	Quantity              uint32   // 偏移 9，长度 4
	Symbol                [8]byte  // 偏移 13，长度 8
	Price                 uint64   // 偏移 21，长度 8
	Reserved              [12]byte // 偏移 29-40：保留/厂商扩展区（含 TIF/Display 等），不透明透传
	MinQuantity           uint32   // 偏移 41，长度 4（附录前最后一个定长字段）
	ExtBlock
}

func (m *ReplaceOrder) MsgType() byte                { return MsgReplaceOrder }
func (m *ReplaceOrder) baseSize() int                { return 45 }
func (m *ReplaceOrder) appendageMode() appendageMode { return appOptional }
func (m *ReplaceOrder) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *ReplaceOrder) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 45)...)
	p := b[off:]
	p[0] = MsgReplaceOrder
	putU32(p[1:], m.ExistingUserRefNum)
	putU32(p[5:], m.ReplacementUserRefNum)
	putU32(p[9:], m.Quantity)
	copy(p[13:21], m.Symbol[:])
	putU64(p[21:], m.Price)
	copy(p[29:41], m.Reserved[:])
	putU32(p[41:], m.MinQuantity)
	return b
}

func (m *ReplaceOrder) decodeFixed(p []byte) {
	m.ExistingUserRefNum = u32(p[1:])
	m.ReplacementUserRefNum = u32(p[5:])
	m.Quantity = u32(p[9:])
	copy(m.Symbol[:], p[13:21])
	m.Price = u64(p[21:])
	copy(m.Reserved[:], p[29:41])
	m.MinQuantity = u32(p[41:])
}

// CancelOrder 对应类型码 'X'，定长基准 9 字节；附录长度字段（偏移 9）可选。
type CancelOrder struct {
	UserRefNum uint32 // 偏移 1，长度 4
	Quantity   uint32 // 偏移 5，长度 4（新的目标订单规模，0 表示全部撤销）
	ExtBlock
}

func (m *CancelOrder) MsgType() byte                { return MsgCancelOrder }
func (m *CancelOrder) baseSize() int                { return 9 }
func (m *CancelOrder) appendageMode() appendageMode { return appOptional }
func (m *CancelOrder) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *CancelOrder) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 9)...)
	p := b[off:]
	p[0] = MsgCancelOrder
	putU32(p[1:], m.UserRefNum)
	putU32(p[5:], m.Quantity)
	return b
}

func (m *CancelOrder) decodeFixed(p []byte) {
	m.UserRefNum = u32(p[1:])
	m.Quantity = u32(p[5:])
}

// ModifyOrder 对应类型码 'M'，定长基准 10 字节；附录长度字段（偏移 10）可选。
type ModifyOrder struct {
	UserRefNum uint32 // 偏移 1，长度 4
	Side       byte   // 偏移 5，长度 1
	Quantity   uint32 // 偏移 6，长度 4
	ExtBlock
}

func (m *ModifyOrder) MsgType() byte                { return MsgModifyOrder }
func (m *ModifyOrder) baseSize() int                { return 10 }
func (m *ModifyOrder) appendageMode() appendageMode { return appOptional }
func (m *ModifyOrder) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *ModifyOrder) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 10)...)
	p := b[off:]
	p[0] = MsgModifyOrder
	putU32(p[1:], m.UserRefNum)
	p[5] = m.Side
	putU32(p[6:], m.Quantity)
	return b
}

func (m *ModifyOrder) decodeFixed(p []byte) {
	m.UserRefNum = u32(p[1:])
	m.Side = p[5]
	m.Quantity = u32(p[6:])
}
