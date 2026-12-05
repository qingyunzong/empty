package merkleclock

import (
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"sort"
)

// CID 是事件的内容标识符：以小写十六进制编码的 32 字节 SHA-256 摘要。
// CID = SHA-256(canonical(parents) || payload)，父列表先排序去重再参与哈希。
type CID string

const (
	// CIDByteLen 是摘要字节长度。
	CIDByteLen = 32
	// CIDLen 是十六进制字符串长度。
	CIDLen = CIDByteLen * 2
	// formatVersion 是规范化编码的格式版本字节，避免不同编码方案产生碰撞歧义。
	formatVersion = 1
)

// ErrMalformedCID 在 CID 不是合法的 64 位小写十六进制串时返回。
var ErrMalformedCID = errors.New("merkleclock: malformed CID")

// Valid 校验 CID 的语法格式。
func (c CID) Valid() error {
	if len(c) != CIDLen {
		return ErrMalformedCID
	}
	if _, err := hex.DecodeString(string(c)); err != nil {
		return ErrMalformedCID
	}
	return nil
}

// Bytes 返回解码后的摘要字节，调用前应保证 CID 合法。
func (c CID) Bytes() []byte {
	b, err := hex.DecodeString(string(c))
	if err != nil {
		panic(ErrMalformedCID)
	}
	return b
}

// String 实现 fmt.Stringer。
func (c CID) String() string { return string(c) }

// canonicalParents 返回排序并去重后的父 CID 列表。
// 规范化后的父列表是事件身份的一部分：无论对端以何种顺序声明父节点，
// 只要内容相同就得到相同 CID；声明顺序与规范化结果不一致会直接导致哈希失配。
func canonicalParents(parents []CID) []CID {
	if len(parents) == 0 {
		return nil
	}
	out := make([]CID, 0, len(parents))
	seen := make(map[CID]struct{}, len(parents))
	for _, p := range parents {
		if _, ok := seen[p]; ok {
			continue
		}
		seen[p] = struct{}{}
		out = append(out, p)
	}
	sortCIDs(out)
	return out
}

func sortCIDs(s []CID) {
	sort.Slice(s, func(i, j int) bool { return s[i] < s[j] })
}

// hashWriter 是 hash.Hash 满足的最小写接口。
type hashWriter interface {
	Write(p []byte) (n int, err error)
}

// writeCanonical 将 parents 与 payload 以长度前缀的无歧义二进制布局写入 h：
//
//	version(1) || parentCount(uint32 BE) || parent[0](32B) || ... ||
//	payloadLen(uint32 BE) || payload
func writeCanonical(h hashWriter, parents []CID, payload []byte) {
	var lenBuf [4]byte
	h.Write([]byte{formatVersion})
	binary.BigEndian.PutUint32(lenBuf[:], uint32(len(parents)))
	h.Write(lenBuf[:])
	for _, p := range parents {
		h.Write(p.Bytes())
	}
	binary.BigEndian.PutUint32(lenBuf[:], uint32(len(payload)))
	h.Write(lenBuf[:])
	h.Write(payload)
}

// CanonicalCID 按 CID = SHA-256(parents || payload) 的规范化定义计算内容标识。
// 传入的父列表会在内部排序去重，payload 不会被修改。
func CanonicalCID(parents []CID, payload []byte) CID {
	h := sha256.New()
	writeCanonical(h, canonicalParents(parents), payload)
	return CID(hex.EncodeToString(h.Sum(nil)))
}
