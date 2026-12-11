// Package rdm 实现 RDM（Remote Device Management）变长帧的流式编解码，
// 适用于大型场馆控光网关等需要从含噪声、截断与错位的字节流中恢复报文的场景。
//
// # 帧格式与校验
//
// 一帧线路字节由 0xCC 0x01 起始子码定界，固定头部 22 字节，随后 1 字节
// 参数数据长度 PDL、PDL 字节参数数据，末尾 2 字节 16 位无符号累加校验和。
// 不含校验和的 Message Length 恒等于 24 + PDL，整帧线路长度为 Message Length + 2。
//
// ParseFrame 按以下顺序做全量校验，任一失败即返回对应的哨兵错误：
//   - 最小长度：Message Length < 24（线路 < 26 字节）→ ErrShortFrame；
//   - 最大长度：线路 > 257 字节 → ErrLongFrame；
//   - 起始子码 0xCC 0x01 → ErrStartCode；
//   - PDL 上限 231 → ErrPDL；
//   - Message Length 与 PDL 闭包 → ErrLengthClosure；
//   - 16 位累加校验和 → ErrChecksum。
//
// # 流式解码
//
// Decoder 接受任意分片方式喂入（整块、随机分片、逐字节），三种喂法对同一条
// 字节流产出完全一致的帧序列。内部使用 257 字约定长缓冲，绝不扩容、绝不 panic，
// 遇到任何畸形数据都在流内重新扫描 0xCC 0x01 定界符并继续解析。
//
// 解码器通过原子自旋锁支持多 goroutine 并发调用，零数据竞争；单写入者场景
// 无竞争时仅需两条原子指令，逐字节喂入的单核吞吐仍可达 40 万帧/秒以上。
//
// # 典型用法
//
//	dec := rdm.NewDecoder(func(f rdm.Frame) {
//	    // 投递到 channel 或拷贝后异步处理，勿在回调内重入解码器。
//	})
//	if _, err := dec.Write(wireBytes); err != nil {
//	    log.Fatal(err)
//	}
//
// 编码侧使用 MarshalFrame / AppendFrame，后者支持复用调用方缓冲区以零分配追加。
package rdm
