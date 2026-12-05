package merkleclock

import "context"

// PeerID 标识对端节点。
type PeerID string

// 协议消息类型标签。
const (
	// MsgAnnounce 广播当前 Heads，触发对端发现缺失 CID。
	MsgAnnounce = "announce"
	// MsgWant 请求单个事件内容，是有界 BFS 补拉的最小单元。
	MsgWant = "want"
	// MsgEvent 返回被请求的事件信封。
	MsgEvent = "event"
)

// Message 是节点间交换的协议信封。
type Message struct {
	// Kind 取 MsgAnnounce / MsgWant / MsgEvent。
	Kind string
	// From 是发送方节点标识。
	From PeerID
	// To 是接收方节点标识，内存 Mesh 据此路由。
	To PeerID
	// Heads 仅在 MsgAnnounce 中使用。
	Heads []CID
	// WantCID 仅在 MsgWant 中使用。
	WantCID CID
	// Event 仅在 MsgEvent 中使用。
	Event WireEvent
}

// Transport 是可插拔的点对点传输抽象。生产环境可基于 libp2p stream、
// QUIC 或 gRPC 实现；包内提供用于测试与嵌入式部署的内存 Mesh。
type Transport interface {
	// ID 返回本节点标识。
	ID() PeerID
	// Peers 返回当前可路由的对端集合。
	Peers() []PeerID
	// Send 向单个对端投递消息；对端不可达时返回错误，由协调器换路重试。
	Send(ctx context.Context, to PeerID, msg Message) error
	// SetHandler 注册消息处理器，Transport 收到消息后异步调用。
	SetHandler(h func(Message))
}
