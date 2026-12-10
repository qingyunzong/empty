package ouch

// Direction 表示解码器面对的交易流方向。
// OUCH 5.0 中 'U'（改单请求/替换确认）与 'M'（修改请求/修改确认）
// 在两个方向上复用相同类型码，因此必须依据方向选择消息构造器。
type Direction uint8

const (
	// SideInbound 解析客户端发往交易所的报单流（O/U/X/M）。
	DirInbound Direction = iota
	// SideOutbound 解析交易所发往客户端的回报流（S/A/U/E/B/C/J/M/T）。
	DirOutbound
)

// messageFactory 为零参构造器，返回带空 ExtBlock 的具体消息指针。
type messageFactory func() Message

var inboundRegistry = map[byte]messageFactory{
	MsgEnterOrder:   func() Message { return &EnterOrder{} },
	MsgReplaceOrder: func() Message { return &ReplaceOrder{} },
	MsgCancelOrder:  func() Message { return &CancelOrder{} },
	MsgModifyOrder:  func() Message { return &ModifyOrder{} },
}

var outboundRegistry = map[byte]messageFactory{
	MsgSystemEvent:         func() Message { return &SystemEvent{} },
	MsgOrderAccepted:       func() Message { return &OrderAccepted{} },
	MsgOrderReplaced:       func() Message { return &OrderReplaced{} },
	MsgOrderExecuted:       func() Message { return &OrderExecuted{} },
	MsgBrokenTrade:         func() Message { return &BrokenTrade{} },
	MsgOrderCanceled:       func() Message { return &OrderCanceled{} },
	MsgOrderRejected:       func() Message { return &OrderRejected{} },
	MsgOrderModified:       func() Message { return &OrderModified{} },
	MsgOrderPriorityUpdate: func() Message { return &OrderPriorityUpdate{} },
}

// registryFor 返回指定方向的类型注册表。
func registryFor(side Direction) map[byte]messageFactory {
	if side == DirOutbound {
		return outboundRegistry
	}
	return inboundRegistry
}
