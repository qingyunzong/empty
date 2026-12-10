package ouch

// DefaultMaxBufferedBytes 是单个解码会话允许缓存的默认上界（4 MiB）。
const DefaultMaxBufferedBytes = 4 << 20

// EventKind 标识 Feed 产出的事件类别。
type EventKind uint8

const (
	// KindFrame 表示成功解析出一个 Soup 控制/数据帧。
	KindFrame EventKind = iota
	// KindMessage 表示成功解析出一帧内含的 OUCH 报文。
	KindMessage
	// KindReject 表示遇到非法帧或非法报文；解码器已自动对齐到下一帧边界。
	KindReject
)

// Event 是流式解码器向调用方交付的单个结果。
type Event struct {
	Kind EventKind
	// Frame 在 KindFrame/KindMessage/KindReject 下均有效；
	// Reject 时 Payload 可能为触发问题的原始帧载荷（仅供诊断，不保证完整）。
	Frame Frame
	// Message 仅在 KindMessage 下有效，为解析后的具体 OUCH 报文。
	Message Message
	// Reject 仅在 KindReject 下有效。
	Reject *Reject
}

// Reject 携带一次拒绝的确定性位置与原因。
type Reject struct {
	// Offset 是被拒帧首字节（即长度字段高字节）在整个喂入字节流中的绝对偏移。
	Offset int64
	// FrameLength 是该帧外层声明的长度；无法读取时为 0。
	FrameLength int
	// Err 为具体哨兵错误，可用 errors.Is 判定。
	Err error
}

// Config 用于配置解码会话。
type Config struct {
	// Direction 选择入站/出站报单注册表，默认 DirInbound。
	Direction Direction
	// MaxBufferedBytes 限制单会话半包缓存上界，默认 DefaultMaxBufferedBytes。
	MaxBufferedBytes int
	// MaxTagValueLength 限制单个附录元素的 Value 长度，默认 254。
	MaxTagValueLength int
	// AllowedTags 非空时，附录标签必须属于该集合，否则拒绝；nil 表示接受任意非零标签。
	AllowedTags map[uint8]struct{}
}

// Option 以函数式选项调整 Config。
type Option func(*Config)

// WithDirection 设置解码方向。
func WithDirection(dir Direction) Option {
	return func(c *Config) { c.Direction = dir }
}

// WithMaxBufferedBytes 设置单会话缓冲上界（字节）。
func WithMaxBufferedBytes(n int) Option {
	return func(c *Config) { c.MaxBufferedBytes = n }
}

// WithMaxTagValueLength 设置单个附录元素 Value 的最大长度。
func WithMaxTagValueLength(n int) Option {
	return func(c *Config) { c.MaxTagValueLength = n }
}

// WithAllowedTags 限制允许出现的附录标签集合。
func WithAllowedTags(tags ...uint8) Option {
	return func(c *Config) {
		m := make(map[uint8]struct{}, len(tags))
		for _, t := range tags {
			m[t] = struct{}{}
		}
		c.AllowedTags = m
	}
}

// Decoder 是单会话、非并发安全的流式解码器。
// 多个交易会话应各自持有独立 Decoder 实例并行使用。
type Decoder struct {
	direction      Direction
	maxBuf         int
	maxTagValue    int
	allowedTags    map[uint8]struct{}
	carry          []byte
	consumed       int64 // 已从流中消费的总字节数，用于计算绝对偏移
	frameStart     int64 // carry 中待处理帧首字节的绝对流偏移
	drainRemaining int   // 超大帧排空模式下仍需丢弃的字节数
}

// NewDecoder 创建解码器并校验配置。
func NewDecoder(opts ...Option) (*Decoder, error) {
	cfg := Config{
		Direction:         DirInbound,
		MaxBufferedBytes:  DefaultMaxBufferedBytes,
		MaxTagValueLength: maxTagValueLength,
	}
	for _, opt := range opts {
		opt(&cfg)
	}
	if cfg.MaxBufferedBytes < soupHeaderLength {
		return nil, ErrInvalidConfig
	}
	if cfg.MaxTagValueLength <= 0 || cfg.MaxTagValueLength > maxTagValueLength {
		return nil, ErrInvalidConfig
	}
	return &Decoder{
		direction:   cfg.Direction,
		maxBuf:      cfg.MaxBufferedBytes,
		maxTagValue: cfg.MaxTagValueLength,
		allowedTags: cfg.AllowedTags,
	}, nil
}

// BufferedBytes 返回当前为等待完整帧而缓存的字节数。
func (d *Decoder) BufferedBytes() int { return len(d.carry) }

// ConsumedBytes 返回已经处理（含丢弃）的累计流字节数。
func (d *Decoder) ConsumedBytes() int64 { return d.consumed }
