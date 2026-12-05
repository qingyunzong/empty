#include "rdma_sim/rdma_core.hpp"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

using namespace rdma_sim;

namespace {

int g_check_count = 0;
int g_failure_count = 0;

struct TestCase {
    const char* name;
    void (*function)();
};

std::vector<TestCase>& test_cases() {
    static std::vector<TestCase> cases;
    return cases;
}

struct TestRegistrar {
    TestRegistrar(const char* name, void (*function)()) {
        test_cases().push_back(TestCase{name, function});
    }
};

#define RDMA_TEST(name)                                                                              \
    static void name();                                                                              \
    static TestRegistrar test_registrar_##name(#name, &name);                                         \
    static void name()

#define CHECK(condition)                                                                             \
    do {                                                                                             \
        ++g_check_count;                                                                             \
        if (!(condition)) {                                                                          \
            ++g_failure_count;                                                                       \
            std::cerr << "CHECK failed: " #condition << " at " << __FILE__ << ':' << __LINE__        \
                      << '\n';                                                                       \
        }                                                                                            \
    } while (0)

#define CHECK_EQ(actual, expected)                                                                  \
    do {                                                                                             \
        auto check_actual_value = (actual);                                                          \
        auto check_expected_value = (expected);                                                     \
        ++g_check_count;                                                                             \
        if (!(check_actual_value == check_expected_value)) {                                         \
            ++g_failure_count;                                                                       \
            std::cerr << "CHECK_EQ failed: " #actual " == " #expected << " at " << __FILE__ << ':'   \
                      << __LINE__ << '\n';                                                           \
        }                                                                                            \
    } while (0)

#define CHECK_NE(actual, expected)                                                                 \
    do {                                                                                             \
        auto check_actual_value = (actual);                                                          \
        auto check_expected_value = (expected);                                                     \
        ++g_check_count;                                                                             \
        if (!(check_actual_value != check_expected_value)) {                                         \
            ++g_failure_count;                                                                      \
            std::cerr << "CHECK_NE failed: " #actual " != " #expected << " at " << __FILE__ << ':'  \
                      << __LINE__ << '\n';                                                           \
        }                                                                                            \
    } while (0)

constexpr AccessFlags kAllMemoryAccess =
    IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE |
    IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_ATOMIC;

QpConfig make_qp_config(uint32_t qp_num, PdId pd_id, size_t sq_capacity = 16,
                        size_t rq_capacity = 16, size_t cq_capacity = 64,
                        uint32_t max_rd_atomic = 1) {
    QpConfig config{};
    config.qp_num = qp_num;
    config.pd_id = pd_id;
    config.sq_capacity = sq_capacity;
    config.rq_capacity = rq_capacity;
    config.cq_capacity = cq_capacity;
    config.max_rd_atomic = max_rd_atomic;
    return config;
}

void bring_up_pair(RdmaFabric& fabric, PdId pd_id, size_t cq_capacity = 64,
                   uint32_t max_rd_atomic = 1) {
    fabric.create_qp(make_qp_config(1, pd_id, 16, 16, cq_capacity, max_rd_atomic));
    fabric.create_qp(make_qp_config(2, pd_id, 16, 16, cq_capacity, max_rd_atomic));
    QueuePair& local = *fabric.qp(1);
    QueuePair& remote = *fabric.qp(2);
    CHECK(local.transition_init());
    CHECK(remote.transition_init());
    connect_qps(local, remote);
    CHECK_EQ(local.state(), QpState::Rts);
    CHECK_EQ(remote.state(), QpState::Rts);
}

WorkCompletion poll_one(QueuePair& qp) {
    WorkCompletion completion{};
    CHECK(qp.poll_cq(completion));
    return completion;
}

const WorkCompletion* find_completion(const std::vector<WorkCompletion>& completions,
                                      uint64_t wr_id) {
    for (const WorkCompletion& completion : completions) {
        if (completion.wr_id == wr_id) {
            return &completion;
        }
    }
    return nullptr;
}

uint64_t read_u64(const MemoryRegion& region, size_t offset) {
    uint64_t value = 0;
    std::memcpy(&value, region.data() + offset, sizeof(value));
    return value;
}

void write_u64(MemoryRegion& region, size_t offset, uint64_t value) {
    std::memcpy(region.data() + offset, &value, sizeof(value));
}

void fill_sequential(MemoryRegion& region) {
    uint8_t* begin = region.data();
    uint8_t* end = begin + region.length();
    std::iota(begin, end, static_cast<uint8_t>(0));
}

void append_range(std::vector<uint8_t>& output, const uint8_t* begin, const uint8_t* end) {
    output.insert(output.end(), begin, end);
}

WorkRequest make_write(uint64_t wr_id, WcOpcode opcode, uint32_t flags,
                       const MemoryRegion& source, uint64_t source_offset,
                       uint32_t source_length, const MemoryRegion& destination,
                       uint64_t destination_offset, uint32_t rkey) {
    WorkRequest request;
    request.wr_id = wr_id;
    request.opcode = opcode;
    request.send_flags = flags;
    request.sgl.push_back(Sge{
        source.address() + source_offset, source_length, source.lkey()
    });
    request.remote_addr = destination.address() + destination_offset;
    request.rkey = rkey == kInvalidKey ? destination.rkey() : rkey;
    return request;
}

} // namespace

RDMA_TEST(test_wc_status_codes_match_verbs_layout) {
    CHECK_EQ(static_cast<int>(WC_SUCCESS), 0);
    CHECK_EQ(static_cast<int>(WC_LOC_LEN_ERR), 1);
    CHECK_EQ(static_cast<int>(WC_LOC_QP_OP_ERR), 2);
    CHECK_EQ(static_cast<int>(WC_LOC_PROT_ERR), 4);
    CHECK_EQ(static_cast<int>(WC_WR_FLUSH_ERR), 5);
    CHECK_EQ(static_cast<int>(WC_REM_ACCESS_ERR), 6);
    CHECK_EQ(static_cast<int>(WC_RNR_RETRY_EXC_ERR), 9);
    CHECK_EQ(static_cast<int>(WC_LOC_RDD_VIOL_ERR), 10);
    CHECK_EQ(static_cast<int>(WC_REM_INV_REQ_ERR), 11);
    CHECK(WC_REMOTE_ACCESS_ERR == WC_REM_ACCESS_ERR);
    CHECK(WC_FLUSH_ERROR == WC_WR_FLUSH_ERR);
}

RDMA_TEST(test_circular_queues_are_bounded_and_fifo) {
    CircularQueue<int> queue(3);
    CHECK(queue.empty());
    CHECK_EQ(queue.capacity(), static_cast<size_t>(3));
    CHECK(queue.push(1));
    CHECK(queue.push(2));
    CHECK(queue.push(3));
    CHECK(queue.full());
    CHECK(!queue.push(4));

    int value = 0;
    CHECK(queue.pop(value));
    CHECK_EQ(value, 1);
    CHECK(queue.push(4));
    CHECK_EQ(queue.size(), static_cast<size_t>(3));
    CHECK_EQ(queue.at_offset(0), 2);
    CHECK_EQ(queue.at_offset(1), 3);
    CHECK_EQ(queue.at_offset(2), 4);

    CHECK(queue.pop(value));
    CHECK_EQ(value, 2);
    CHECK(queue.pop(value));
    CHECK_EQ(value, 3);
    CHECK(queue.pop(value));
    CHECK_EQ(value, 4);
    CHECK(queue.empty());

    CompletionQueue cq(2);
    CHECK(cq.push(WorkCompletion{}));
    CHECK(cq.push(WorkCompletion{}));
    CHECK(!cq.push(WorkCompletion{}));
    WorkCompletion completion;
    CHECK(cq.poll(completion));
    CHECK(cq.push(WorkCompletion{}));
    CHECK_EQ(cq.size(), static_cast<size_t>(2));
}

RDMA_TEST(test_qp_state_machine_transitions) {
    MemoryProtection memory;
    PdId pd_id = memory.create_pd();
    QueuePair qp(memory, make_qp_config(1, pd_id, 4, 4, 8));
    QueuePair peer(memory, make_qp_config(2, pd_id, 4, 4, 8));

    CHECK_EQ(qp.state(), QpState::Reset);
    CHECK(!qp.transition_rts());
    CHECK(qp.transition_init());
    CHECK_EQ(qp.state(), QpState::Init);
    CHECK(qp.transition_rtr(peer));
    CHECK_EQ(qp.state(), QpState::Rtr);
    CHECK_EQ(qp.peer(), &peer);
    CHECK(qp.transition_rts());
    CHECK_EQ(qp.state(), QpState::Rts);

    qp.enter_sqe();
    CHECK_EQ(qp.state(), QpState::Sqe);
    qp.enter_error();
    CHECK_EQ(qp.state(), QpState::Err);
    CHECK(!qp.transition_rts());
    qp.reset();
    CHECK_EQ(qp.state(), QpState::Reset);
    CHECK_EQ(qp.peer(), nullptr);
}

RDMA_TEST(test_pd_mr_registration_data_and_key_rotation) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    MemoryRegion& region = fabric.register_region(
        pd_id, 64, kAllMemoryAccess);

    uint32_t old_lkey = region.lkey();
    uint32_t old_rkey = region.rkey();
    CHECK_NE(old_lkey, kInvalidKey);
    CHECK_NE(old_rkey, kInvalidKey);
    CHECK(fabric.memory().find_lkey(old_lkey) == &region);
    CHECK(fabric.memory().find_rkey(old_rkey) == &region);

    const char message[] = "rdma-memory-protection";
    region.copy_from(region.address(), message, sizeof(message) - 1);
    char read_back[sizeof(message)] = {};
    region.copy_to(region.address(), read_back, sizeof(message) - 1);
    CHECK(std::string(read_back) == "rdma-memory-protection");

    KeyRotation rotation = fabric.rotate_keys(region.id());
    CHECK_NE(rotation.lkey, old_lkey);
    CHECK_NE(rotation.rkey, old_rkey);
    CHECK_EQ(rotation.version, static_cast<uint64_t>(2));
    CHECK(fabric.memory().find_lkey(old_lkey) == nullptr);
    CHECK(fabric.memory().find_rkey(old_rkey) == nullptr);
    CHECK(fabric.memory().find_lkey(rotation.lkey) == &region);
    CHECK(fabric.memory().find_rkey(rotation.rkey) == &region);
    CHECK_EQ(region.key_version(), static_cast<uint64_t>(2));

    MrId region_id = region.id();
    CHECK(fabric.invalidate_region(region_id));
    CHECK(fabric.memory().find_rkey(rotation.rkey) == nullptr);
    CHECK(!fabric.invalidate_region(region_id));
}

RDMA_TEST(test_multisge_write_ordering_and_read_visibility) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    bring_up_pair(fabric, pd_id, 16);
    QueuePair& qp = *fabric.qp(1);

    MemoryRegion& source = fabric.register_region(pd_id, 128, kAllMemoryAccess);
    MemoryRegion& destination = fabric.register_region(
        pd_id, 128, IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ);
    MemoryRegion& read_destination = fabric.register_region(
        pd_id, 128, IBV_ACCESS_LOCAL_WRITE);
    fill_sequential(source);

    WorkRequest multi_write;
    multi_write.wr_id = 100;
    multi_write.opcode = WcOpcode::RdmaWrite;
    multi_write.send_flags = IBV_SEND_SIGNALED;
    multi_write.sgl = {
        Sge{source.address() + 0, 4, source.lkey()},
        Sge{source.address() + 8, 8, source.lkey()},
        Sge{source.address() + 24, 20, source.lkey()}
    };
    multi_write.remote_addr = destination.address() + 16;
    multi_write.rkey = destination.rkey();
    PostResult post_result = qp.post_send(multi_write);
    CHECK(post_result.accepted);

    WorkCompletion write_completion = poll_one(qp);
    CHECK_EQ(write_completion.status, WC_SUCCESS);
    CHECK_EQ(write_completion.opcode, WcOpcode::RdmaWrite);
    CHECK_EQ(write_completion.wr_id, static_cast<uint64_t>(100));
    CHECK_EQ(write_completion.byte_len, static_cast<uint64_t>(32));
    CHECK_EQ(qp.cq_pending(), static_cast<size_t>(0));

    std::vector<uint8_t> expected;
    append_range(expected, source.data() + 0, source.data() + 4);
    append_range(expected, source.data() + 8, source.data() + 16);
    append_range(expected, source.data() + 24, source.data() + 44);
    CHECK_EQ(expected.size(), static_cast<size_t>(32));
    CHECK(std::memcmp(destination.data() + 16, expected.data(), expected.size()) == 0);

    for (size_t index = 80; index < 88; ++index) {
        source.data()[index] = 0xAA;
    }

    WorkRequest first_write;
    first_write.wr_id = 110;
    first_write.opcode = WcOpcode::RdmaWrite;
    first_write.send_flags = 0;
    first_write.sgl.push_back(Sge{source.address() + 64, 16, source.lkey()});
    first_write.remote_addr = destination.address() + 64;
    first_write.rkey = destination.rkey();

    WorkRequest overlapping_write;
    overlapping_write.wr_id = 111;
    overlapping_write.opcode = WcOpcode::RdmaWrite;
    overlapping_write.send_flags = IBV_SEND_SIGNALED;
    overlapping_write.sgl.push_back(Sge{source.address() + 80, 8, source.lkey()});
    overlapping_write.remote_addr = destination.address() + 72;
    overlapping_write.rkey = destination.rkey();

    WorkRequest ordered_read;
    ordered_read.wr_id = 120;
    ordered_read.opcode = WcOpcode::RdmaRead;
    ordered_read.send_flags = IBV_SEND_SIGNALED;
    ordered_read.sgl = {
        Sge{read_destination.address() + 0, 16, read_destination.lkey()},
        Sge{read_destination.address() + 16, 16, read_destination.lkey()}
    };
    ordered_read.remote_addr = destination.address() + 64;
    ordered_read.rkey = destination.rkey();

    CHECK(qp.enqueue_send(first_write).accepted);
    CHECK(qp.enqueue_send(overlapping_write).accepted);
    CHECK(qp.enqueue_send(ordered_read).accepted);
    CHECK_EQ(qp.sq_used(), static_cast<size_t>(3));
    qp.pump_sq();
    CHECK_EQ(qp.state(), QpState::Rts);
    CHECK_EQ(qp.cq_pending(), static_cast<size_t>(1));
    qp.complete_pending_reads();

    std::vector<WorkCompletion> completions;
    qp.drain_cq(completions);
    CHECK_EQ(completions.size(), static_cast<size_t>(2));
    const WorkCompletion* overlap_cqe = find_completion(completions, 111);
    const WorkCompletion* read_cqe = find_completion(completions, 120);
    CHECK(overlap_cqe != nullptr);
    CHECK(read_cqe != nullptr);
    if (overlap_cqe != nullptr) {
        CHECK_EQ(overlap_cqe->status, WC_SUCCESS);
    }
    if (read_cqe != nullptr) {
        CHECK_EQ(read_cqe->status, WC_SUCCESS);
        CHECK_EQ(read_cqe->opcode, WcOpcode::RdmaRead);
        CHECK_EQ(read_cqe->byte_len, static_cast<uint64_t>(32));
    }
    CHECK_EQ(qp.sq_used(), static_cast<size_t>(0));
    CHECK_EQ(read_destination.data()[0], static_cast<uint8_t>(64));
    CHECK_EQ(read_destination.data()[7], static_cast<uint8_t>(71));
    CHECK_EQ(read_destination.data()[8], static_cast<uint8_t>(0xAA));
    CHECK_EQ(read_destination.data()[15], static_cast<uint8_t>(0xAA));
    CHECK_EQ(read_destination.data()[16], static_cast<uint8_t>(0));
    CHECK_EQ(read_destination.data()[23], static_cast<uint8_t>(0));
}

RDMA_TEST(test_signaled_completion_recycles_unsignaled_sq_slots) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    bring_up_pair(fabric, pd_id, 16);
    QueuePair& qp = *fabric.qp(1);
    MemoryRegion& source = fabric.register_region(pd_id, 64, kAllMemoryAccess);
    MemoryRegion& destination = fabric.register_region(
        pd_id, 64, IBV_ACCESS_REMOTE_WRITE);
    std::memset(source.data(), 0x5A, source.length());

    WorkRequest unsignaled_one = make_write(
        200, WcOpcode::RdmaWrite, 0, source, 0, 8, destination, 0, kInvalidKey);
    WorkRequest unsignaled_two = make_write(
        201, WcOpcode::RdmaWrite, 0, source, 8, 8, destination, 8, kInvalidKey);
    WorkRequest signaled = make_write(
        202, WcOpcode::RdmaWrite, IBV_SEND_SIGNALED,
        source, 16, 8, destination, 16, kInvalidKey);

    CHECK(qp.post_send(unsignaled_one).accepted);
    CHECK_EQ(qp.cq_pending(), static_cast<size_t>(0));
    CHECK_EQ(qp.sq_used(), static_cast<size_t>(1));

    CHECK(qp.post_send(unsignaled_two).accepted);
    CHECK_EQ(qp.cq_pending(), static_cast<size_t>(0));
    CHECK_EQ(qp.sq_used(), static_cast<size_t>(2));

    CHECK(qp.post_send(signaled).accepted);
    CHECK_EQ(qp.sq_used(), static_cast<size_t>(0));
    CHECK_EQ(qp.cq_pending(), static_cast<size_t>(1));

    WorkCompletion completion = poll_one(qp);
    CHECK_EQ(completion.status, WC_SUCCESS);
    CHECK_EQ(completion.wr_id, static_cast<uint64_t>(202));
    CHECK_EQ(qp.cq_pending(), static_cast<size_t>(0));
    CHECK(std::memcmp(destination.data(), source.data(), 24) == 0);

    WorkRequest unsignaled_failure = make_write(
        203, WcOpcode::RdmaWrite, 0, source, 0, 8, destination, 32, 999999U);
    CHECK(qp.post_send(unsignaled_failure).accepted);
    CHECK_EQ(qp.state(), QpState::Err);
    CHECK_EQ(qp.sq_used(), static_cast<size_t>(0));
    CHECK_EQ(qp.cq_pending(), static_cast<size_t>(1));
    WorkCompletion error_completion = poll_one(qp);
    CHECK_EQ(error_completion.wr_id, static_cast<uint64_t>(203));
    CHECK_EQ(error_completion.status, WC_REMOTE_ACCESS_ERR);
}

RDMA_TEST(test_cross_pd_local_sge_is_rejected_and_qp_errors) {
    MemoryProtection memory;
    PdId foreign_pd = memory.create_pd();
    PdId local_pd = memory.create_pd();
    MemoryRegion& foreign_region = memory.register_region(foreign_pd, 64, kAllMemoryAccess);
    MemoryRegion& local_destination = memory.register_region(
        local_pd, 64, IBV_ACCESS_REMOTE_WRITE);

    QueuePair qp(memory, make_qp_config(1, local_pd));
    QueuePair peer(memory, make_qp_config(2, local_pd));
    CHECK(qp.transition_init());
    CHECK(qp.transition_rtr(peer));
    CHECK(qp.transition_rts());

    WorkRequest request;
    request.wr_id = 300;
    request.opcode = WcOpcode::RdmaWrite;
    request.send_flags = IBV_SEND_SIGNALED;
    request.sgl.push_back(Sge{foreign_region.address(), 16, foreign_region.lkey()});
    request.remote_addr = local_destination.address();
    request.rkey = local_destination.rkey();

    CHECK(qp.post_send(request).accepted);
    CHECK_EQ(qp.state(), QpState::Err);
    WorkCompletion completion = poll_one(qp);
    CHECK_EQ(completion.wr_id, static_cast<uint64_t>(300));
    CHECK_EQ(completion.status, WC_LOC_PROT_ERR);
}

RDMA_TEST(test_local_sge_out_of_bounds_returns_length_error) {
    MemoryProtection memory;
    PdId pd_id = memory.create_pd();
    MemoryRegion& region = memory.register_region(pd_id, 32, kAllMemoryAccess);
    QueuePair qp(memory, make_qp_config(1, pd_id));
    QueuePair peer(memory, make_qp_config(2, pd_id));
    CHECK(qp.transition_init());
    CHECK(qp.transition_rtr(peer));
    CHECK(qp.transition_rts());

    WorkRequest request;
    request.wr_id = 310;
    request.opcode = WcOpcode::RdmaWrite;
    request.send_flags = IBV_SEND_SIGNALED;
    request.sgl.push_back(Sge{region.address() + 20, 16, region.lkey()});
    request.remote_addr = region.address();
    request.rkey = region.rkey();

    CHECK(qp.post_send(request).accepted);
    CHECK_EQ(qp.state(), QpState::Err);
    WorkCompletion completion = poll_one(qp);
    CHECK_EQ(completion.status, WC_LOC_LEN_ERR);
}

RDMA_TEST(test_rotated_rkey_fails_immediately_with_remote_access_error) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    bring_up_pair(fabric, pd_id);
    QueuePair& qp = *fabric.qp(1);
    MemoryRegion& source = fabric.register_region(pd_id, 64, kAllMemoryAccess);
    MemoryRegion& target = fabric.register_region(
        pd_id, 64, IBV_ACCESS_REMOTE_WRITE);

    uint32_t old_rkey = target.rkey();
    KeyRotation rotation = fabric.rotate_keys(target.id());
    CHECK_NE(rotation.rkey, old_rkey);

    WorkRequest request = make_write(
        320, WcOpcode::RdmaWrite, IBV_SEND_SIGNALED,
        source, 0, 8, target, 32, old_rkey);
    CHECK(qp.post_send(request).accepted);
    CHECK_EQ(qp.state(), QpState::Err);
    WorkCompletion completion = poll_one(qp);
    CHECK_EQ(completion.wr_id, static_cast<uint64_t>(320));
    CHECK_EQ(completion.status, WC_REMOTE_ACCESS_ERR);

    QueuePair& healthy_qp = *fabric.qp(2);
    WorkRequest fresh_request = make_write(
        321, WcOpcode::RdmaWrite, IBV_SEND_SIGNALED,
        source, 0, 8, target, 0, rotation.rkey);
    CHECK(healthy_qp.post_send(fresh_request).accepted);
    WorkCompletion healthy_completion = poll_one(healthy_qp);
    CHECK_EQ(healthy_completion.status, WC_SUCCESS);
}

RDMA_TEST(test_invalidated_rkey_fails_with_remote_access_error) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    bring_up_pair(fabric, pd_id);
    QueuePair& qp = *fabric.qp(1);
    MemoryRegion& source = fabric.register_region(pd_id, 64, kAllMemoryAccess);
    MemoryRegion& target = fabric.register_region(
        pd_id, 64, IBV_ACCESS_REMOTE_WRITE);

    uint64_t target_address = target.address();
    uint32_t target_rkey = target.rkey();
    CHECK(fabric.invalidate_region(target.id()));

    WorkRequest request;
    request.wr_id = 340;
    request.opcode = WcOpcode::RdmaWrite;
    request.send_flags = IBV_SEND_SIGNALED;
    request.sgl.push_back(Sge{source.address(), 8, source.lkey()});
    request.remote_addr = target_address;
    request.rkey = target_rkey;

    CHECK(qp.post_send(request).accepted);
    CHECK_EQ(qp.state(), QpState::Err);
    WorkCompletion completion = poll_one(qp);
    CHECK_EQ(completion.wr_id, static_cast<uint64_t>(340));
    CHECK_EQ(completion.status, WC_REMOTE_ACCESS_ERR);
}

RDMA_TEST(test_remote_write_permission_and_range_are_checked) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    bring_up_pair(fabric, pd_id);
    QueuePair& qp = *fabric.qp(1);
    MemoryRegion& source = fabric.register_region(pd_id, 64, kAllMemoryAccess);
    MemoryRegion& read_only_remote = fabric.register_region(
        pd_id, 64, IBV_ACCESS_REMOTE_READ);

    WorkRequest permission_request = make_write(
        330, WcOpcode::RdmaWrite, IBV_SEND_SIGNALED,
        source, 0, 8, read_only_remote, 0, kInvalidKey);
    CHECK(qp.post_send(permission_request).accepted);
    CHECK_EQ(qp.state(), QpState::Err);
    WorkCompletion permission_cqe = poll_one(qp);
    CHECK_EQ(permission_cqe.status, WC_REMOTE_ACCESS_ERR);

    QueuePair& second_qp = *fabric.qp(2);
    MemoryRegion& bounded_remote = fabric.register_region(
        pd_id, 32, IBV_ACCESS_REMOTE_WRITE);
    WorkRequest range_request = make_write(
        331, WcOpcode::RdmaWrite, IBV_SEND_SIGNALED,
        source, 0, 16, bounded_remote, 24, kInvalidKey);
    CHECK(second_qp.post_send(range_request).accepted);
    CHECK_EQ(second_qp.state(), QpState::Err);
    WorkCompletion range_cqe = poll_one(second_qp);
    CHECK_EQ(range_cqe.status, WC_REMOTE_ACCESS_ERR);
}

RDMA_TEST(test_send_recv_with_multiple_sge) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    bring_up_pair(fabric, pd_id);
    QueuePair& sender = *fabric.qp(1);
    QueuePair& receiver = *fabric.qp(2);

    MemoryRegion& source = fabric.register_region(pd_id, 16, kAllMemoryAccess);
    std::memcpy(source.data(), "ABCDEFGH", 8);
    MemoryRegion& receive_buffer = fabric.register_region(
        pd_id, 16, IBV_ACCESS_LOCAL_WRITE);

    RecvWorkRequest receive;
    receive.wr_id = 400;
    receive.sgl = {
        Sge{receive_buffer.address() + 0, 4, receive_buffer.lkey()},
        Sge{receive_buffer.address() + 4, 4, receive_buffer.lkey()}
    };
    CHECK(receiver.post_recv(receive).accepted);
    CHECK_EQ(receiver.rq_used(), static_cast<size_t>(1));

    WorkRequest send;
    send.wr_id = 401;
    send.opcode = WcOpcode::Send;
    send.send_flags = IBV_SEND_SIGNALED;
    send.sgl = {
        Sge{source.address() + 0, 4, source.lkey()},
        Sge{source.address() + 4, 4, source.lkey()}
    };
    CHECK(sender.post_send(send).accepted);

    WorkCompletion send_cqe = poll_one(sender);
    CHECK_EQ(send_cqe.status, WC_SUCCESS);
    CHECK_EQ(send_cqe.opcode, WcOpcode::Send);
    CHECK_EQ(send_cqe.wr_id, static_cast<uint64_t>(401));
    CHECK_EQ(send_cqe.byte_len, static_cast<uint64_t>(8));

    WorkCompletion recv_cqe = poll_one(receiver);
    CHECK_EQ(recv_cqe.status, WC_SUCCESS);
    CHECK_EQ(recv_cqe.opcode, WcOpcode::Recv);
    CHECK_EQ(recv_cqe.wr_id, static_cast<uint64_t>(400));
    CHECK_EQ(recv_cqe.byte_len, static_cast<uint64_t>(8));
    CHECK_EQ(recv_cqe.peer_qp_num, static_cast<uint32_t>(1));
    CHECK_EQ(receiver.rq_used(), static_cast<size_t>(0));
    CHECK(std::memcmp(receive_buffer.data(), "ABCDEFGH", 8) == 0);
}

RDMA_TEST(test_write_with_immediate_consumes_rq_and_receives_imm) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    bring_up_pair(fabric, pd_id);
    QueuePair& sender = *fabric.qp(1);
    QueuePair& receiver = *fabric.qp(2);

    MemoryRegion& source = fabric.register_region(pd_id, 64, kAllMemoryAccess);
    MemoryRegion& destination = fabric.register_region(
        pd_id, 64, IBV_ACCESS_REMOTE_WRITE);
    MemoryRegion& receive_buffer = fabric.register_region(
        pd_id, 64, IBV_ACCESS_LOCAL_WRITE);
    std::memset(source.data(), 0x7A, 8);

    RecvWorkRequest receive;
    receive.wr_id = 500;
    receive.sgl.push_back(Sge{receive_buffer.address(), 64, receive_buffer.lkey()});
    CHECK(receiver.post_recv(receive).accepted);
    CHECK_EQ(receiver.rq_used(), static_cast<size_t>(1));

    WorkRequest write_with_imm;
    write_with_imm.wr_id = 501;
    write_with_imm.opcode = WcOpcode::RdmaWriteWithImm;
    write_with_imm.send_flags = IBV_SEND_SIGNALED;
    write_with_imm.sgl.push_back(Sge{source.address(), 8, source.lkey()});
    write_with_imm.remote_addr = destination.address();
    write_with_imm.rkey = destination.rkey();
    write_with_imm.immediate_data = 0x12345678U;

    CHECK(sender.post_send(write_with_imm).accepted);
    WorkCompletion sender_cqe = poll_one(sender);
    CHECK_EQ(sender_cqe.status, WC_SUCCESS);
    CHECK_EQ(sender_cqe.opcode, WcOpcode::RdmaWrite);
    CHECK_EQ(sender_cqe.wr_id, static_cast<uint64_t>(501));
    CHECK_EQ(sender_cqe.byte_len, static_cast<uint64_t>(8));
    CHECK_EQ(sender.cq_pending(), static_cast<size_t>(0));

    CHECK_EQ(receiver.rq_used(), static_cast<size_t>(0));
    WorkCompletion receiver_cqe = poll_one(receiver);
    CHECK_EQ(receiver_cqe.status, WC_SUCCESS);
    CHECK_EQ(receiver_cqe.opcode, WcOpcode::RecvRdmaWithImm);
    CHECK_EQ(receiver_cqe.wr_id, static_cast<uint64_t>(500));
    CHECK(receiver_cqe.has_immediate);
    CHECK_EQ(receiver_cqe.immediate_data, 0x12345678U);
    CHECK_EQ(receiver_cqe.peer_qp_num, static_cast<uint32_t>(1));
    CHECK_EQ(receiver.cq_pending(), static_cast<size_t>(0));
    CHECK(std::memcmp(destination.data(), source.data(), 8) == 0);
}

RDMA_TEST(test_write_with_immediate_without_rq_returns_rnr_and_errors) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    bring_up_pair(fabric, pd_id);
    QueuePair& sender = *fabric.qp(1);
    MemoryRegion& source = fabric.register_region(pd_id, 32, kAllMemoryAccess);
    MemoryRegion& destination = fabric.register_region(
        pd_id, 32, IBV_ACCESS_REMOTE_WRITE);

    WorkRequest request = make_write(
        510, WcOpcode::RdmaWriteWithImm, IBV_SEND_SIGNALED,
        source, 0, 8, destination, 0, kInvalidKey);
    request.immediate_data = 1;
    CHECK(sender.post_send(request).accepted);
    CHECK_EQ(sender.state(), QpState::Err);
    WorkCompletion completion = poll_one(sender);
    CHECK_EQ(completion.status, WC_RNR_RETRY_EXC_ERR);
}

RDMA_TEST(test_cascade_flush_after_remote_access_error) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    bring_up_pair(fabric, pd_id, 32);
    QueuePair& qp = *fabric.qp(1);

    MemoryRegion& source = fabric.register_region(pd_id, 64, kAllMemoryAccess);
    MemoryRegion& destination = fabric.register_region(
        pd_id, 64, IBV_ACCESS_REMOTE_WRITE);
    MemoryRegion& receive_buffer = fabric.register_region(
        pd_id, 64, IBV_ACCESS_LOCAL_WRITE);

    RecvWorkRequest receive;
    receive.wr_id = 700;
    receive.sgl.push_back(Sge{receive_buffer.address(), 64, receive_buffer.lkey()});
    CHECK(qp.post_recv(receive).accepted);
    CHECK_EQ(qp.rq_used(), static_cast<size_t>(1));

    WorkRequest bad_request = make_write(
        701, WcOpcode::RdmaWrite, IBV_SEND_SIGNALED,
        source, 0, 8, destination, 0, 999999U);
    WorkRequest flushed_write_one = make_write(
        702, WcOpcode::RdmaWrite, IBV_SEND_SIGNALED,
        source, 0, 8, destination, 8, kInvalidKey);
    WorkRequest flushed_write_two = make_write(
        703, WcOpcode::RdmaWrite, 0,
        source, 8, 8, destination, 16, kInvalidKey);

    CHECK(qp.enqueue_send(bad_request).accepted);
    CHECK(qp.enqueue_send(flushed_write_one).accepted);
    CHECK(qp.enqueue_send(flushed_write_two).accepted);
    CHECK_EQ(qp.sq_used(), static_cast<size_t>(3));

    qp.pump_sq();
    CHECK_EQ(qp.state(), QpState::Err);
    CHECK_EQ(qp.sq_used(), static_cast<size_t>(0));
    CHECK_EQ(qp.rq_used(), static_cast<size_t>(0));

    std::vector<WorkCompletion> completions;
    CHECK_EQ(qp.drain_cq(completions), static_cast<size_t>(4));
    const WorkCompletion* bad_cqe = find_completion(completions, 701);
    const WorkCompletion* flush_one = find_completion(completions, 702);
    const WorkCompletion* flush_two = find_completion(completions, 703);
    const WorkCompletion* recv_flush = find_completion(completions, 700);

    CHECK(bad_cqe != nullptr);
    CHECK(flush_one != nullptr);
    CHECK(flush_two != nullptr);
    CHECK(recv_flush != nullptr);
    if (bad_cqe != nullptr) {
        CHECK_EQ(bad_cqe->status, WC_REMOTE_ACCESS_ERR);
    }
    if (flush_one != nullptr) {
        CHECK_EQ(flush_one->status, WC_WR_FLUSH_ERR);
        CHECK_EQ(flush_one->opcode, WcOpcode::RdmaWrite);
    }
    if (flush_two != nullptr) {
        CHECK_EQ(flush_two->status, WC_WR_FLUSH_ERR);
        CHECK_EQ(flush_two->opcode, WcOpcode::RdmaWrite);
    }
    if (recv_flush != nullptr) {
        CHECK_EQ(recv_flush->status, WC_WR_FLUSH_ERR);
        CHECK_EQ(recv_flush->opcode, WcOpcode::Recv);
    }

    WorkRequest after_error = make_write(
        704, WcOpcode::RdmaWrite, IBV_SEND_SIGNALED,
        source, 0, 8, destination, 0, kInvalidKey);
    PostResult rejected = qp.post_send(after_error);
    CHECK(!rejected.accepted);
    CHECK_EQ(rejected.status, WC_LOC_QP_OP_ERR);
}

RDMA_TEST(test_atomic_cas_success_mismatch_and_permission) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    bring_up_pair(fabric, pd_id);
    QueuePair& qp = *fabric.qp(1);

    MemoryRegion& atomic_region = fabric.register_region(
        pd_id, 16, IBV_ACCESS_REMOTE_ATOMIC);
    write_u64(atomic_region, 0, 42);

    WorkRequest cas;
    cas.wr_id = 800;
    cas.opcode = WcOpcode::AtomicCas;
    cas.send_flags = IBV_SEND_SIGNALED;
    cas.remote_addr = atomic_region.address();
    cas.rkey = atomic_region.rkey();
    cas.atomic_compare = 42;
    cas.atomic_swap = 100;
    CHECK(qp.post_send(cas).accepted);
    WorkCompletion cas_cqe = poll_one(qp);
    CHECK_EQ(cas_cqe.status, WC_SUCCESS);
    CHECK_EQ(cas_cqe.opcode, WcOpcode::AtomicCas);
    CHECK_EQ(cas_cqe.atomic_old, static_cast<uint64_t>(42));
    CHECK_EQ(read_u64(atomic_region, 0), static_cast<uint64_t>(100));

    cas.wr_id = 801;
    cas.atomic_compare = 42;
    cas.atomic_swap = 200;
    CHECK(qp.post_send(cas).accepted);
    WorkCompletion mismatch_cqe = poll_one(qp);
    CHECK_EQ(mismatch_cqe.status, WC_SUCCESS);
    CHECK_EQ(mismatch_cqe.atomic_old, static_cast<uint64_t>(100));
    CHECK_EQ(read_u64(atomic_region, 0), static_cast<uint64_t>(100));

    MemoryRegion& non_atomic_region = fabric.register_region(
        pd_id, 16, IBV_ACCESS_REMOTE_READ);
    cas.wr_id = 802;
    cas.rkey = non_atomic_region.rkey();
    cas.atomic_compare = 100;
    cas.atomic_swap = 200;
    CHECK(qp.post_send(cas).accepted);
    CHECK_EQ(qp.state(), QpState::Err);
    WorkCompletion denied_cqe = poll_one(qp);
    CHECK_EQ(denied_cqe.status, WC_REMOTE_ACCESS_ERR);
}

RDMA_TEST(test_rdma_read_respects_max_rd_atomic_limit_and_flushes) {
    RdmaFabric fabric;
    PdId pd_id = fabric.create_pd();
    bring_up_pair(fabric, pd_id, 32, 1);
    QueuePair& qp = *fabric.qp(1);

    MemoryRegion& local_buffer = fabric.register_region(
        pd_id, 64, IBV_ACCESS_LOCAL_WRITE);
    MemoryRegion& remote_buffer = fabric.register_region(
        pd_id, 64, IBV_ACCESS_REMOTE_READ);
    std::memset(remote_buffer.data(), 0x33, remote_buffer.length());

    WorkRequest read_one;
    read_one.wr_id = 900;
    read_one.opcode = WcOpcode::RdmaRead;
    read_one.send_flags = IBV_SEND_SIGNALED;
    read_one.sgl.push_back(Sge{local_buffer.address(), 8, local_buffer.lkey()});
    read_one.remote_addr = remote_buffer.address();
    read_one.rkey = remote_buffer.rkey();

    WorkRequest read_two = read_one;
    read_two.wr_id = 901;
    read_two.sgl[0].addr = local_buffer.address() + 8;
    read_two.remote_addr = remote_buffer.address() + 8;

    CHECK(qp.enqueue_send(read_one).accepted);
    CHECK(qp.enqueue_send(read_two).accepted);
    CHECK_EQ(qp.sq_used(), static_cast<size_t>(2));
    qp.pump_sq();

    CHECK_EQ(qp.state(), QpState::Err);
    CHECK_EQ(qp.sq_used(), static_cast<size_t>(0));
    CHECK_EQ(qp.outstanding_rd_atomic(), static_cast<uint32_t>(0));

    std::vector<WorkCompletion> completions;
    CHECK_EQ(qp.drain_cq(completions), static_cast<size_t>(2));
    const WorkCompletion* violation = find_completion(completions, 901);
    const WorkCompletion* flushed_read = find_completion(completions, 900);
    CHECK(violation != nullptr);
    CHECK(flushed_read != nullptr);
    if (violation != nullptr) {
        CHECK_EQ(violation->status, WC_LOC_RDD_VIOL_ERR);
        CHECK_EQ(violation->opcode, WcOpcode::RdmaRead);
    }
    if (flushed_read != nullptr) {
        CHECK_EQ(flushed_read->status, WC_WR_FLUSH_ERR);
        CHECK_EQ(flushed_read->opcode, WcOpcode::RdmaRead);
    }
}

RDMA_TEST(test_fabric_rejects_unknown_pd_and_duplicate_qp) {
    RdmaFabric fabric;
    bool threw_unknown_pd = false;
    try {
        fabric.register_region(999U, 16, IBV_ACCESS_LOCAL_WRITE);
    } catch (const std::invalid_argument&) {
        threw_unknown_pd = true;
    }
    CHECK(threw_unknown_pd);

    PdId pd_id = fabric.create_pd();
    fabric.create_qp(make_qp_config(1, pd_id));
    bool threw_duplicate_qp = false;
    try {
        fabric.create_qp(make_qp_config(1, pd_id));
    } catch (const std::invalid_argument&) {
        threw_duplicate_qp = true;
    }
    CHECK(threw_duplicate_qp);
}

int main() {
    int failures_before = g_failure_count;
    (void)failures_before;

    for (const TestCase& test_case : test_cases()) {
        std::cout << "[ RUN      ] " << test_case.name << '\n';
        int previous_failures = g_failure_count;
        test_case.function();
        if (g_failure_count == previous_failures) {
            std::cout << "[       OK ] " << test_case.name << '\n';
        } else {
            std::cout << "[  FAILED  ] " << test_case.name << '\n';
        }
    }

    std::cout << "rdma_core tests: " << test_cases().size()
              << " cases, " << g_check_count << " checks, "
              << g_failure_count << " failures\n";
    return g_failure_count == 0 ? 0 : 1;
}
