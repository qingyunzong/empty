// Package msgpack 提供面向流式链路的 MessagePack 编解码能力，针对边缘消息总线的
// 半包、粘包与畸形帧场景做了防御性设计。
//
// 核心保证：
//   - 所有长度字段（fixmap/fixarray、str8/16/32、bin8/16/32、ext8/16/16/32、
//     fixext 与 timestamp）在读取 payload 前先与剩余字节比对，越界返回显式错误，
//     绝不索引越界或写穿缓冲。
//   - 同一份线路数据无论整块、随机切片还是逐字节喂入，解码出的事件序列完全一致。
//   - StreamDecoder 与 Decoder 均为每连接一个实例、不含共享可变状态；
//     多路并发请为每条连接创建独立实例。
//   - 单连接缓冲工作集硬封顶 MaxBuffer（128KiB），超限返回 ErrFrameTooLarge。
//   - 截断（ErrTruncated）与等待更多分片（ErrIncomplete）区别于畸形硬错误；
//     内部短缓冲信号不会逃逸到包 API。
//
// 典型用法：
//
//	dec := msgpack.NewDecoder(conn) // conn 实现 io.Reader
//	for {
//	    event, err := dec.Next()
//	    if err == io.EOF { break }
//	    if err != nil {
//	        // 畸形或截断：记录并断开该连接，进程不会 panic
//	        return err
//	    }
//	    handle(event)
//	}
//
// 非阻塞、由调用方持有分片的场景使用 StreamDecoder：
//
//	sd := msgpack.NewStreamDecoder()
//	_ = sd.Feed(chunk)
//	for {
//	    event, err := sd.Next()
//	    if errors.Is(err, msgpack.ErrIncomplete) { break } // 等下一个分片
//	    if err != nil { return err }                       // 硬错误，重建解码器
//	    handle(event)
//	}
package msgpack
