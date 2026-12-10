package ouch

// 出站（交易所 -> 客户端）OUCH 5.0 报文。
// 所有事件类报文均以 8 字节纳秒时间戳起始（位于类型码之后）。
// 对于规范中随版本演进的厂商/保留字段，统一以不透明字节数组保留，
// 从而在未知具体语义时仍可保证解码-编码的字节级往返一致，且不会越界。

// SystemEvent 对应类型码 'S'，载荷固定 10 字节，不携带附录。
type SystemEvent struct {
	Timestamp uint64 // 偏移 1，长度 8
	EventCode byte   // 偏移 9，长度 1
	ExtBlock
}

func (m *SystemEvent) MsgType() byte                { return MsgSystemEvent }
func (m *SystemEvent) baseSize() int                { return 10 }
func (m *SystemEvent) appendageMode() appendageMode { return appNone }
func (m *SystemEvent) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *SystemEvent) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 10)...)
	p := b[off:]
	p[0] = MsgSystemEvent
	putU64(p[1:], m.Timestamp)
	p[9] = m.EventCode
	return b
}

func (m *SystemEvent) decodeFixed(p []byte) {
	m.Timestamp = u64(p[1:])
	m.EventCode = p[9]
}

// OrderAccepted 对应类型码 'A'，定长基准 66 字节，附录长度字段位于偏移 66。
// 已确认锚点：TIF@34、OrderRefNum@43、Capacity@48、ISO@49、CrossType@50、
// OrderState@51、CIOrdID@52..65；偏移 35-42 为不透明保留区。
type OrderAccepted struct {
	Timestamp      uint64   // 偏移 1，长度 8
	UserRefNum     uint32   // 偏移 9，长度 4
	Side           byte     // 偏移 13，长度 1
	Quantity       uint32   // 偏移 14，长度 4
	Symbol         [8]byte  // 偏移 18，长度 8
	Price          uint64   // 偏移 26，长度 8
	TimeInForce    byte     // 偏移 34，长度 1
	Reserved       [8]byte  // 偏移 35-42：保留/厂商区，不透明透传
	OrderRefNum    uint64   // 偏移 43，长度 8
	Capacity       byte     // 偏移 51，长度 1
	ISOEligibility byte     // 偏移 52，长度 1
	CrossType      byte     // 偏移 53，长度 1
	OrderState     byte     // 偏移 54，长度 1
	CIOrdID        [12]byte // 偏移 55-66：客户订单标识，不透明定长保留
	ExtBlock
}

func (m *OrderAccepted) MsgType() byte                { return MsgOrderAccepted }
func (m *OrderAccepted) baseSize() int                { return 66 }
func (m *OrderAccepted) appendageMode() appendageMode { return appRequired }
func (m *OrderAccepted) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *OrderAccepted) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 66)...)
	p := b[off:]
	p[0] = MsgOrderAccepted
	putU64(p[1:], m.Timestamp)
	putU32(p[9:], m.UserRefNum)
	p[13] = m.Side
	putU32(p[14:], m.Quantity)
	copy(p[18:26], m.Symbol[:])
	putU64(p[26:], m.Price)
	p[34] = m.TimeInForce
	copy(p[35:43], m.Reserved[:])
	putU64(p[43:], m.OrderRefNum)
	p[51] = m.Capacity
	p[52] = m.ISOEligibility
	p[53] = m.CrossType
	p[54] = m.OrderState
	copy(p[55:67], m.CIOrdID[:])
	return b
}

func (m *OrderAccepted) decodeFixed(p []byte) {
	m.Timestamp = u64(p[1:])
	m.UserRefNum = u32(p[9:])
	m.Side = p[13]
	m.Quantity = u32(p[14:])
	copy(m.Symbol[:], p[18:26])
	m.Price = u64(p[26:])
	m.TimeInForce = p[34]
	copy(m.Reserved[:], p[35:43])
	m.OrderRefNum = u64(p[43:])
	m.Capacity = p[51]
	m.ISOEligibility = p[52]
	m.CrossType = p[53]
	m.OrderState = p[54]
	copy(m.CIOrdID[:], p[55:67])
}

// OrderReplaced 对应类型码 'U'，定长基准 62 字节，附录长度字段位于偏移 62。
type OrderReplaced struct {
	Timestamp      uint64  // 偏移 1，长度 8
	UserRefNum     uint32  // 偏移 9，长度 4
	Side           byte    // 偏移 13，长度 1
	Quantity       uint32  // 偏移 14，长度 4
	Symbol         [8]byte // 偏移 18，长度 8
	Price          uint64  // 偏移 26，长度 8
	TimeInForce    byte    // 偏移 34，长度 1
	Reserved       [8]byte // 偏移 35-42：保留/厂商区，不透明透传
	OrderRefNum    uint64  // 偏移 43，长度 8
	Capacity       byte    // 偏移 51，长度 1
	ISOEligibility byte    // 偏移 52，长度 1
	CrossType      byte    // 偏移 53，长度 1
	OrderState     byte    // 偏移 54，长度 1
	CIOrdID        [8]byte // 偏移 55-62：客户订单标识，不透明定长保留
	ExtBlock
}

func (m *OrderReplaced) MsgType() byte                { return MsgOrderReplaced }
func (m *OrderReplaced) baseSize() int                { return 62 }
func (m *OrderReplaced) appendageMode() appendageMode { return appRequired }
func (m *OrderReplaced) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *OrderReplaced) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 62)...)
	p := b[off:]
	p[0] = MsgOrderReplaced
	putU64(p[1:], m.Timestamp)
	putU32(p[9:], m.UserRefNum)
	p[13] = m.Side
	putU32(p[14:], m.Quantity)
	copy(p[18:26], m.Symbol[:])
	putU64(p[26:], m.Price)
	p[34] = m.TimeInForce
	copy(p[35:43], m.Reserved[:])
	putU64(p[43:], m.OrderRefNum)
	p[51] = m.Capacity
	p[52] = m.ISOEligibility
	p[53] = m.CrossType
	p[54] = m.OrderState
	copy(p[55:63], m.CIOrdID[:])
	return b
}

func (m *OrderReplaced) decodeFixed(p []byte) {
	m.Timestamp = u64(p[1:])
	m.UserRefNum = u32(p[9:])
	m.Side = p[13]
	m.Quantity = u32(p[14:])
	copy(m.Symbol[:], p[18:26])
	m.Price = u64(p[26:])
	m.TimeInForce = p[34]
	copy(m.Reserved[:], p[35:43])
	m.OrderRefNum = u64(p[43:])
	m.Capacity = p[51]
	m.ISOEligibility = p[52]
	m.CrossType = p[53]
	m.OrderState = p[54]
	copy(m.CIOrdID[:], p[55:63])
}

// OrderExecuted 对应类型码 'E'，定长基准 34 字节，附录长度字段位于偏移 34。
type OrderExecuted struct {
	Timestamp     uint64 // 偏移 1，长度 8
	UserRefNum    uint32 // 偏移 9，长度 4
	Quantity      uint32 // 偏移 13，长度 4
	Price         uint64 // 偏移 17，长度 8
	LiquidityFlag byte   // 偏移 25，长度 1
	MatchNumber   uint64 // 偏移 26，长度 8
	ExtBlock
}

func (m *OrderExecuted) MsgType() byte                { return MsgOrderExecuted }
func (m *OrderExecuted) baseSize() int                { return 34 }
func (m *OrderExecuted) appendageMode() appendageMode { return appRequired }
func (m *OrderExecuted) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *OrderExecuted) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 34)...)
	p := b[off:]
	p[0] = MsgOrderExecuted
	putU64(p[1:], m.Timestamp)
	putU32(p[9:], m.UserRefNum)
	putU32(p[13:], m.Quantity)
	putU64(p[17:], m.Price)
	p[25] = m.LiquidityFlag
	putU64(p[26:], m.MatchNumber)
	return b
}

func (m *OrderExecuted) decodeFixed(p []byte) {
	m.Timestamp = u64(p[1:])
	m.UserRefNum = u32(p[9:])
	m.Quantity = u32(p[13:])
	m.Price = u64(p[17:])
	m.LiquidityFlag = p[25]
	m.MatchNumber = u64(p[26:])
}

// BrokenTrade 对应类型码 'B'，定长基准 18 字节，附录长度字段位于偏移 18。
type BrokenTrade struct {
	Timestamp   uint64 // 偏移 1，长度 8
	MatchNumber uint64 // 偏移 9，长度 8
	Reason      byte   // 偏移 17，长度 1
	ExtBlock
}

func (m *BrokenTrade) MsgType() byte                { return MsgBrokenTrade }
func (m *BrokenTrade) baseSize() int                { return 18 }
func (m *BrokenTrade) appendageMode() appendageMode { return appRequired }
func (m *BrokenTrade) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *BrokenTrade) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 18)...)
	p := b[off:]
	p[0] = MsgBrokenTrade
	putU64(p[1:], m.Timestamp)
	putU64(p[9:], m.MatchNumber)
	p[17] = m.Reason
	return b
}

func (m *BrokenTrade) decodeFixed(p []byte) {
	m.Timestamp = u64(p[1:])
	m.MatchNumber = u64(p[9:])
	m.Reason = p[17]
}

// OrderCanceled 对应类型码 'C'，定长基准 18 字节，附录长度字段位于偏移 18。
type OrderCanceled struct {
	Timestamp  uint64 // 偏移 1，长度 8
	UserRefNum uint32 // 偏移 9，长度 4
	Quantity   uint32 // 偏移 13，长度 4
	CancelCode byte   // 偏移 17，长度 1
	ExtBlock
}

func (m *OrderCanceled) MsgType() byte                { return MsgOrderCanceled }
func (m *OrderCanceled) baseSize() int                { return 18 }
func (m *OrderCanceled) appendageMode() appendageMode { return appRequired }
func (m *OrderCanceled) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *OrderCanceled) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 18)...)
	p := b[off:]
	p[0] = MsgOrderCanceled
	putU64(p[1:], m.Timestamp)
	putU32(p[9:], m.UserRefNum)
	putU32(p[13:], m.Quantity)
	p[17] = m.CancelCode
	return b
}

func (m *OrderCanceled) decodeFixed(p []byte) {
	m.Timestamp = u64(p[1:])
	m.UserRefNum = u32(p[9:])
	m.Quantity = u32(p[13:])
	m.CancelCode = p[17]
}

// OrderRejected 对应类型码 'J'，定长基准 14 字节，附录长度字段位于偏移 14。
type OrderRejected struct {
	Timestamp    uint64 // 偏移 1，长度 8
	UserRefNum   uint32 // 偏移 9，长度 4
	RejectReason byte   // 偏移 13，长度 1
	ExtBlock
}

func (m *OrderRejected) MsgType() byte                { return MsgOrderRejected }
func (m *OrderRejected) baseSize() int                { return 14 }
func (m *OrderRejected) appendageMode() appendageMode { return appRequired }
func (m *OrderRejected) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *OrderRejected) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 14)...)
	p := b[off:]
	p[0] = MsgOrderRejected
	putU64(p[1:], m.Timestamp)
	putU32(p[9:], m.UserRefNum)
	p[13] = m.RejectReason
	return b
}

func (m *OrderRejected) decodeFixed(p []byte) {
	m.Timestamp = u64(p[1:])
	m.UserRefNum = u32(p[9:])
	m.RejectReason = p[13]
}

// OrderModified 对应类型码 'M'，定长基准 18 字节，附录长度字段位于偏移 18。
type OrderModified struct {
	Timestamp  uint64 // 偏移 1，长度 8
	UserRefNum uint32 // 偏移 9，长度 4
	Side       byte   // 偏移 13，长度 1
	Quantity   uint32 // 偏移 14，长度 4
	ExtBlock
}

func (m *OrderModified) MsgType() byte                { return MsgOrderModified }
func (m *OrderModified) baseSize() int                { return 18 }
func (m *OrderModified) appendageMode() appendageMode { return appRequired }
func (m *OrderModified) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *OrderModified) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 18)...)
	p := b[off:]
	p[0] = MsgOrderModified
	putU64(p[1:], m.Timestamp)
	putU32(p[9:], m.UserRefNum)
	p[13] = m.Side
	putU32(p[14:], m.Quantity)
	return b
}

func (m *OrderModified) decodeFixed(p []byte) {
	m.Timestamp = u64(p[1:])
	m.UserRefNum = u32(p[9:])
	m.Side = p[13]
	m.Quantity = u32(p[14:])
}

// OrderPriorityUpdate 对应类型码 'T'，定长基准 31 字节，附录长度字段位于偏移 31。
// 优先级更新携带新的限价、展示属性与交易所分配的新订单引用号。
type OrderPriorityUpdate struct {
	Timestamp   uint64  // 偏移 1，长度 8
	UserRefNum  uint32  // 偏移 9，长度 4
	Price       uint64  // 偏移 13，长度 8
	Display     byte    // 偏移 21，长度 1
	Reserved    [3]byte // 偏移 22-24：对齐保留区，不透明透传
	OrderRefNum uint64  // 偏移 25，长度 8（结束于偏移 33 之前）
	ExtBlock
}

func (m *OrderPriorityUpdate) MsgType() byte                { return MsgOrderPriorityUpdate }
func (m *OrderPriorityUpdate) baseSize() int                { return 33 }
func (m *OrderPriorityUpdate) appendageMode() appendageMode { return appRequired }
func (m *OrderPriorityUpdate) appendage() *ExtBlock         { return &m.ExtBlock }

func (m *OrderPriorityUpdate) encodeFixed(b []byte) []byte {
	off := len(b)
	b = append(b, make([]byte, 33)...)
	p := b[off:]
	p[0] = MsgOrderPriorityUpdate
	putU64(p[1:], m.Timestamp)
	putU32(p[9:], m.UserRefNum)
	putU64(p[13:], m.Price)
	p[21] = m.Display
	copy(p[22:25], m.Reserved[:])
	putU64(p[25:], m.OrderRefNum)
	return b
}

func (m *OrderPriorityUpdate) decodeFixed(p []byte) {
	m.Timestamp = u64(p[1:])
	m.UserRefNum = u32(p[9:])
	m.Price = u64(p[13:])
	m.Display = p[21]
	copy(m.Reserved[:], p[22:25])
	m.OrderRefNum = u64(p[25:])
}
