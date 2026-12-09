远程桌面审计代理在分片流上解析 RFB（VNC）服务端帧缓冲更新（Raw、CopyRect、RRE、Hextile、ZRLE）报文时，矩形坐标与宽高相加溢出当前视口或 16 位整型、ZRLE/RRE 子流尺寸超出载体及 SetColourMapEntries 溢出常导致内存崩溃。请构建可导入 Go 审计代理的 RFB 流式增量编解码校验包，确保逐字节切分等价、内存严格封顶并在竞态扫描下零异常。
