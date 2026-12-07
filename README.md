PostgreSQL 在多事务并发对同一行加共享行锁（FOR KEY SHARE、FOR SHARE、FOR NO KEY UPDATE、FOR UPDATE）时，通过 MultiXact 机制将多个事务 XID 与锁模式打包为单个 32 位 MultiXactId，并分别落在 pg_multixact/offsets 与 pg_multixact/members 两组 SLRU 段文件中，同时在 32 位回绕与 VACUUM FREEZE 截断时保证崩溃一致性。请在当前仓库中用纯标准库 C++17 实现一个可嵌入数据库内核的 MultiXact 双 SLRU 存储与回绕协调引擎库（零外部依赖，提供 CMake 构建与公共头文件接口，开启 `-Wall -Wextra -Wconversion -Werror`）。

核心要求如下：
1. 双 SLRU 分页存储与 32 位回绕算术：实现 `offsets`（每页 8192 字节，固定 2048 个 uint32 偏移项，每段 32 页）与 `members`（每页 8192 字节，按每组 4 个成员打包为 1 字节 flags 加 4 个 uint32 XID 共 20 字节的分组布局，单页 409 组共 1636 成员，每段 32 页）两套固定槽位 LRU 缓存；所有 MultiXactId 与 MultiXactOffset 比较均须按 32 位模回绕语义处理，且跳过保留值 0（`InvalidMultiXactId`）与非法偏移。
2. 行锁组合创建、缓存命中与锁升级：提供 `create_multixact(members)`（去重并按 XID 规范化排序，兼容同一事务同时持有共享锁与更新锁的组合状态）和 `expand_multixact(old_mxid, new_xid, lock_mode)`；支持内存哈希缓存命中复用相同成员集合；当 `old_mxid` 中的部分或全部成员已不在活跃事务快照视野内时，能够修剪已结束事务成员并在仅剩单个活跃事务时返回可降级标记，避免无意义膨胀。
3. 回绕防护水位与阻塞策略：维护 `next_mxid`、`oldest_mxid`、`next_offset`、`oldest_offset` 四个全局水位；实现基于 `member_stop_limit` 与 `mxid_stop_limit` 的双维度回绕保护——当接近回绕阈值时发出 `WARN_WRAPAROUND` 告警，超过硬停机线（stop limit）时拒绝一切新分配并返回明确错误码，直到 `advance_oldest_and_truncate` 推进最老活跃水位并安全回收旧 SLRU 段文件（支持跨 2^32 回绕边界的段号回收且不得误删当前活跃段）。
4. 崩溃恢复与 WAL 重放：实现 WAL 记录编解码与重放引擎，覆盖 `ZERO_OFF_PAGE`、`ZERO_MEM_PAGE`、`CREATE_ID`（含 mxid、起始 offset、成员列表及跨页/跨段写入）与 `TRUNCATE_ID`（含新旧 oldest_mxid 与 oldest_offset）；重放须严格幂等，且能在写入 offsets 与 members 之间发生崩溃（torn create）后正确重建一致状态、不丢失已提交 MultiXact 或破坏段文件边界。
5. 验收与测试：提供覆盖 32 位回绕边界（如 `0xFFFFFFF0` 跨越 `0x00000010`）、成员跨页与跨段、硬停机拒绝与释放、热缓存命中与锁升级修剪、以及 torn create 崩溃恢复与幂等重放的 C++ 自动化测试套件。
