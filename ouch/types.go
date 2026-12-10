package ouch

// 本文件定义 SoupBinTCP 外层包类型、OUCH 5.0 报单类型码以及附录标签。
// 字段命名与《OUCH 5.0 Order Entry Specification》保持一致：
// 报单标识使用 4 字节 UserRefNum，价格为 8 字节定点整数，
// 可选附录统一采用 “2 字节 AppendageLength + TagValue 序列” 的线格式。

// SoupBinTCP 包类型（Packet Type）。
const (
	PacketHeartbeat     byte = 'H' // 心跳包，无载荷
	PacketLoginRequest  byte = 'L' // 登录请求（旁路审计下透传）
	PacketLoginAccepted byte = 'A' // 登录接受（透传）
	PacketLoginRejected byte = 'J' // 登录拒绝（透传）
	PacketSequencedData byte = 'S' // 有序数据包，载荷为一条 OUCH 报文
	PacketUnsequenced   byte = 'U' // 无序数据包，载荷为一条 OUCH 报文
	PacketEndOfSession  byte = 'E' // 会话结束（透传）
	PacketLogoutRequest byte = 'O' // 登出请求（透传）
)

// OUCH 5.0 报单类型码（Message Type）。
const (
	MsgEnterOrder          byte = 'O' // 入站：下单
	MsgReplaceOrder        byte = 'U' // 入站：改单（替换）
	MsgCancelOrder         byte = 'X' // 入站：撤单（减量）
	MsgModifyOrder         byte = 'M' // 入站：改单（不影响优先级）
	MsgSystemEvent         byte = 'S' // 出站：系统事件
	MsgOrderAccepted       byte = 'A' // 出站：订单接受
	MsgOrderReplaced       byte = 'U' // 出站：替换确认（与入站改单复用类型码，按方向区分）
	MsgOrderExecuted       byte = 'E' // 出站：成交回报
	MsgBrokenTrade         byte = 'B' // 出站：错单
	MsgOrderCanceled       byte = 'C' // 出站：订单撤销
	MsgOrderRejected       byte = 'J' // 出站：订单拒绝
	MsgOrderModified       byte = 'M' // 出站：修改确认（与入站修改复用类型码）
	MsgOrderPriorityUpdate byte = 'T' // 出站：优先级更新
)

// Side 表示买卖方向。
type Side byte

const (
	SideBuy             Side = 'B' // 买入
	SideSell            Side = 'S' // 卖出
	SideSellShort       Side = 'T' // 卖空
	SideSellShortExempt Side = 'E' // 豁免卖空
)

// 附录 B 中的常见 OptionTag 取值。标签为 1 字节无符号整数，0 被保留并视为非法。
const (
	TagFirm            uint8 = 1
	TagMinQty          uint8 = 2
	TagCustomerType    uint8 = 3
	TagMaxFloor        uint8 = 4
	TagPriceType       uint8 = 5
	TagPegOffset       uint8 = 6
	TagDiscretionPrice uint8 = 7
	TagPostOnly        uint8 = 8
	TagExpireTime      uint8 = 9
	TagTradeNow        uint8 = 10
	TagHandleInst      uint8 = 11
	TagGroupID         uint8 = 24
	TagSide            uint8 = 27
	TagUserRefIdx      uint8 = 29
)

// Extension 是一个 TagValue 附录元素的内存表示。
// 线格式为 Length(1) + OptionTag(1) + OptionValue(Length-1)，
// 因此单个元素的 Value 最长为 254 字节，超出即触发 ErrAppendageOverflow。
type Extension struct {
	Tag   uint8
	Value []byte
}

// ExtBlock 内嵌于所有承载可选附录的 OUCH 报文。
// Extensions 为 nil 或空切片时，编码出的 AppendageLength 为 0。
type ExtBlock struct {
	Extensions []Extension
}

// GetExtension 返回指定标签的附录值；不存在时 ok 为 false。
func (b ExtBlock) GetExtension(tag uint8) (value []byte, ok bool) {
	for i := range b.Extensions {
		if b.Extensions[i].Tag == tag {
			return b.Extensions[i].Value, true
		}
	}
	return nil, false
}

// Message 由所有具体 OUCH 报文结构实现。
type Message interface {
	// MsgType 返回线格式上的单字节报单类型码。
	MsgType() byte
	// baseSize 返回不含附录长度字段与附录本体的定长部分字节数。
	baseSize() int
	// appendageMode 声明该报单类型附录的承载方式。
	appendageMode() appendageMode
	// appendage 返回该报文内嵌的可选附录块。
	appendage() *ExtBlock
	// encodeFixed 将定长字段（含首字节类型码）写入 b 并返回扩容后的切片。
	encodeFixed(b []byte) []byte
	// decodeFixed 从 p（长度恰为 fixedSize）读取定长字段。
	decodeFixed(p []byte)
}

// appendageMode 描述报单类型与可选附录之间的关系。
type appendageMode uint8

const (
	// appNone 表示该报单类型不允许携带附录，载荷必须恰为 baseSize 字节。
	appNone appendageMode = iota
	// appOptional 表示附录长度字段可省略；载荷要么恰为 baseSize，要么至少含 2 字节附录长度。
	appOptional
	// appRequired 表示附录长度字段始终存在，载荷必须至少为 baseSize+2 字节。
	appRequired
)
