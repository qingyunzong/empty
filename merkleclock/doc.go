// Package merkleclock 实现可嵌入边缘同步代理的 Merkle Clock 因果 DAG 存储
// 与反熵（anti-entropy）补拉协调，仅依赖 Go 标准库。
//
// # 数据模型
//
// 每次状态变更被封装为不可变事件 Event，其内容标识按规范化定义计算：

//	CID = SHA-256(version || len(parents) || parents... || len(payload) || payload)
//
// 父 CID 列表先排序去重再参与哈希，因此同一内容在任何节点上得到同一 CID；
// 长度前缀的二进制布局杜绝跨字段拼接碰撞。事件组成只承认因果边的有向无环图。
//
// 本地写入（Store.LocalAdd）以当前全部并发 Heads 作为有序父列表，原子地把
// Heads 收敛为 {newCID}；远端并发分支会让 Heads 自然包含多个并发头，直到
// 下一次写入或显式合并节点归并。
//
// # 反熵补拉
//
// Coordinator 周期性广播轻量 Heads（MsgAnnounce）。对端发现未知 CID 后发起
// 有界广度优先的单事件请求（MsgWant / MsgEvent），每轮请求数受
// MaxWantsPerRound 约束，单请求在途超时后换路重试，超过 MaxAttempts 有界放弃。
// 祖先未集齐的事件先进入 pending 隔离区，绝不提前交付；祖先完整且哈希校验
// 通过后，按“高度优先、同高度按 CID 字典序”的确定性拓扑序逐一触发 DeliverFunc，
// 每个事件在节点生命周期内恰好交付一次。
//
// # 防御与修剪
//
// 存储层拒绝 CID 语法非法、内容哈希失配、自环父引用、父扇出超限与超深畸形链
// （高度一律本地重算，不信任任何远端声明），拒绝原因通过 RejectCount 暴露。
// Store.Prune 在检查点可达、隔离区为空的前提下截断不可达冷分支，被截断祖先
// 以墓碑（CID -> 高度）形式继续参与校验；快照支持 gob 导出/导入与冷重启恢复，
// 已归档冷事件重新到达会被忽略而不会复活。
package merkleclock
