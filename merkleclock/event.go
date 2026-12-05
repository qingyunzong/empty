package merkleclock

// RejectReason 标识一个被拒绝摄入的畸形/伪造事件的具体原因。
type RejectReason string

const (
	// RejectMalformedCID：声明的 CID 不是合法摘要。
	RejectMalformedCID RejectReason = "malformed-cid"
	// RejectHashMismatch：重算摘要与声明 CID 不一致（损坏或伪造）。
	RejectHashMismatch RejectReason = "hash-mismatch"
	// RejectSelfParent：事件把自身声明为自己的父节点（自环）。
	RejectSelfParent RejectReason = "self-parent"
	// RejectUnknownParent：父 CID 语法非法。
	RejectUnknownParent RejectReason = "bad-parent-cid"
	// RejectTooDeep：父链高度超过 MaxHeight，判定为超深畸形链。
	RejectTooDeep RejectReason = "chain-too-deep"
	// RejectTooManyParents：父数量超过 MaxParents。
	RejectTooManyParents RejectReason = "too-many-parents"
)

// Event 是 Merkle Clock DAG 中的不可变节点。
// 其身份由 CanonicalCID(Parents, Payload) 唯一确定；Height 是本地派生属性，
// 不参与哈希，因此对端在 Height 上撒谎不会被信任，提交时一律重算。
type Event struct {
	CID     CID
	Parents []CID
	Payload []byte
	Height  uint64
}

// WireEvent 是节点之间传输的事件信封，仅携带内容寻址所需的字段。
type WireEvent struct {
	DeclaredCID CID
	Parents     []CID
	Payload     []byte
}

// EventFromWire 从网络信封构造本地事件视图，不做任何校验。
func EventFromWire(w WireEvent) *Event {
	return &Event{
		CID:     w.DeclaredCID,
		Parents: append([]CID(nil), w.Parents...),
		Payload: append([]byte(nil), w.Payload...),
	}
}

// Wire 返回供 Transport 发送的网络信封。
func (e *Event) Wire() WireEvent {
	return WireEvent{
		DeclaredCID: e.CID,
		Parents:     append([]CID(nil), e.Parents...),
		Payload:     append([]byte(nil), e.Payload...),
	}
}

// validateShape 只做不依赖本地状态的纯内容校验：
// CID 语法、父列表语法、自环、父数量以及内容哈希重算。
// 通过校验的事件其 Parents 已被规范化（排序去重）。
func validateShape(w WireEvent, maxParents int) (*Event, RejectReason) {
	if err := w.DeclaredCID.Valid(); err != nil {
		return nil, RejectMalformedCID
	}
	if len(w.Parents) > maxParents {
		return nil, RejectTooManyParents
	}
	normalized := canonicalParents(w.Parents)
	for _, p := range normalized {
		if err := p.Valid(); err != nil {
			return nil, RejectUnknownParent
		}
		if p == w.DeclaredCID {
			return nil, RejectSelfParent
		}
	}
	actual := CanonicalCID(normalized, w.Payload)
	if actual != w.DeclaredCID {
		return nil, RejectHashMismatch
	}
	return &Event{
		CID:     w.DeclaredCID,
		Parents: normalized,
		Payload: append([]byte(nil), w.Payload...),
	}, ""
}
