#include "pnfs/layout_state_machine.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iostream>
#include <random>
#include <string>
#include <vector>

using namespace pnfs;

namespace {

int g_check_count = 0;
int g_failure_count = 0;

void checkTrue(bool condition, const char* expression, const char* file, int line) {
    ++g_check_count;
    if (!condition) {
        ++g_failure_count;
        std::cerr << "[FAIL] " << file << ':' << line << " CHECK(" << expression
                  << ")\n";
    }
}

template <typename Actual, typename Expected>
void checkEqual(const Actual& actual,
                const Expected& expected,
                const char* actual_expression,
                const char* expected_expression,
                const char* file,
                int line) {
    ++g_check_count;
    if (static_cast<bool>(actual == expected)) {
        return;
    }
    ++g_failure_count;
    std::cerr << "[FAIL] " << file << ':' << line << " CHECK_EQ(" << actual_expression
              << ", " << expected_expression << ") comparison failed\n";
}

#define CHECK(...) \
    checkTrue(static_cast<bool>(__VA_ARGS__), #__VA_ARGS__, __FILE__, __LINE__)
#define CHECK_EQ(actual, expected) \
    checkEqual((actual), (expected), #actual, #expected, __FILE__, __LINE__)
#define CHECK_STATUS(result, expected_status) \
    do { \
        const auto& status_result = (result); \
        CHECK_EQ(status_result.status, expected_status); \
        if (status_result.status != expected_status) { \
            std::cerr << "    error: " << status_result.error << '\n'; \
        } \
    } while (0)

LayoutGetRequest makeGetRequest(const std::string& client_id,
                               const FileHandle& file_handle,
                               Range range,
                               IoMode mode = IoMode::Read,
                               uint64_t now_ms = 10,
                               bool return_on_close = false,
                               StateId observed_state_id = StateId{}) {
    LayoutGetRequest request;
    request.client_id = client_id;
    request.file_handle = file_handle;
    request.range = range;
    request.mode = mode;
    request.now_ms = now_ms;
    request.return_on_close = return_on_close;
    request.observed_state_id = observed_state_id;
    return request;
}

LayoutReturnRequest makeReturnRequest(const std::string& client_id,
                                     const FileHandle& file_handle,
                                     const StateId& state_id,
                                     bool partial,
                                     Range range,
                                     uint64_t now_ms,
                                     uint64_t recall_id = 0) {
    LayoutReturnRequest request;
    request.client_id = client_id;
    request.file_handle = file_handle;
    request.state_id = state_id;
    request.partial = partial;
    request.range = range;
    request.now_ms = now_ms;
    request.recall_id = recall_id;
    return request;
}

bool hasRange(const std::vector<LayoutSegment>& segments,
              uint64_t offset,
              uint64_t length,
              IoMode mode) {
    for (const LayoutSegment& segment : segments) {
        if (segment.mode == mode && segment.range.offset == offset &&
            segment.range.length == length) {
            return true;
        }
    }
    return false;
}

void checkInvariants(const PnfsLayoutCoordinator& coordinator) {
    const std::vector<LayoutSegment> segments = coordinator.allLayouts();
    for (std::size_t index = 0; index < segments.size(); ++index) {
        const LayoutSegment& segment = segments[index];
        const auto token = coordinator.token(segment.ds_token_id);
        CHECK(token.has_value());
        CHECK(token->valid);

        for (std::size_t other_index = index + 1; other_index < segments.size();
             ++other_index) {
            const LayoutSegment& other = segments[other_index];
            if (segment.file_handle != other.file_handle ||
                segment.client_id == other.client_id) {
                continue;
            }
            const bool read_read = segment.mode == IoMode::Read &&
                                    other.mode == IoMode::Read;
            CHECK(!(!read_read && segment.range.overlaps(other.range)));
        }
    }
}

void testIntervalPrimitives() {
    CHECK(Range{0, 10}.overlaps(Range{5, 5}));
    CHECK(!Range{0, 10}.overlaps(Range{10, 5}));
    CHECK(Range{0, 10}.touches(Range{10, 5}));
    CHECK(Range{0, 10}.contains(Range{2, 3}));
    CHECK(!Range{0, 10}.contains(Range{9, 2}));
    CHECK(!Range{std::numeric_limits<uint64_t>::max(), 1}.valid());

    const std::vector<Range> merged =
        mergeIntervals({Range{10, 10}, Range{0, 5}, Range{5, 5}});
    CHECK_EQ(merged.size(), std::size_t{1});
    CHECK_EQ(merged[0].offset, uint64_t{0});
    CHECK_EQ(merged[0].length, uint64_t{20});

    const std::vector<Range> pieces =
        subtractInterval(Range{0, 100}, Range{40, 10});
    CHECK_EQ(pieces.size(), std::size_t{2});
    CHECK_EQ(pieces[0].offset, uint64_t{0});
    CHECK_EQ(pieces[0].length, uint64_t{40});
    CHECK_EQ(pieces[1].offset, uint64_t{50});
    CHECK_EQ(pieces[1].length, uint64_t{50});

    const auto intersection = intersectIntervals(Range{0, 100}, Range{40, 20});
    CHECK(intersection.has_value());
    CHECK_EQ(intersection->offset, uint64_t{40});
    CHECK_EQ(intersection->length, uint64_t{20});
}

void testMergePartialReturnAndClose() {
    const FileHandle file = "merge-partial.bin";
    PnfsLayoutCoordinator coordinator(Config{5000});
    coordinator.registerFile(file, 4096);

    LayoutGetResult first = coordinator.layoutGet(
        makeGetRequest("client-a", file, Range{0, 1000}, IoMode::Read, 10, true));
    CHECK_STATUS(first, NfsStatus::Ok);
    CHECK_EQ(first.layouts.size(), std::size_t{1});
    CHECK_EQ(first.layouts[0].state_id.seqid, uint32_t{1});
    CHECK(first.layouts[0].return_on_close);
    const StateId first_state = first.layouts[0].state_id;

    LayoutGetResult merged = coordinator.layoutGet(makeGetRequest(
        "client-a", file, Range{800, 400}, IoMode::Read, 20, true, first_state));
    CHECK_STATUS(merged, NfsStatus::Ok);
    CHECK_EQ(merged.layouts.size(), std::size_t{1});
    CHECK_EQ(merged.layouts[0].range.offset, uint64_t{0});
    CHECK_EQ(merged.layouts[0].range.length, uint64_t{1200});
    CHECK_EQ(merged.layouts[0].state_id.seqid, uint32_t{2});
    CHECK(merged.layouts[0].return_on_close);
    const StateId merged_state = merged.layouts[0].state_id;

    LayoutReturnResult partial = coordinator.layoutReturn(makeReturnRequest(
        "client-a", file, merged_state, true, Range{400, 100}, 30));
    CHECK_STATUS(partial, NfsStatus::Ok);
    CHECK_EQ(partial.remaining.size(), std::size_t{2});
    CHECK(hasRange(partial.remaining, 0, 400, IoMode::Read));
    CHECK(hasRange(partial.remaining, 500, 700, IoMode::Read));
    for (const LayoutSegment& segment : partial.remaining) {
        CHECK(segment.return_on_close);
        CHECK_EQ(segment.state_id.seqid, merged_state.seqid);
    }

    LayoutReturnResult closed = coordinator.closeFile("client-a", file, 40);
    CHECK_STATUS(closed, NfsStatus::Ok);
    CHECK(coordinator.layouts("client-a", file).empty());

    LayoutGetResult persistent = coordinator.layoutGet(
        makeGetRequest("client-a", file, Range{0, 100}, IoMode::Read, 50, false));
    CHECK_STATUS(persistent, NfsStatus::Ok);
    CHECK_EQ(persistent.layouts[0].state_id.seqid, uint32_t{3});
    LayoutReturnResult close_without_flag = coordinator.closeFile("client-a", file, 60);
    CHECK_STATUS(close_without_flag, NfsStatus::Ok);
    CHECK_EQ(coordinator.layouts("client-a", file).size(), std::size_t{1});
}

void testSeqidBarrierAndCommit() {
    const FileHandle file = "commit-seq.bin";
    PnfsLayoutCoordinator coordinator(Config{5000});
    coordinator.registerFile(file, 128);

    LayoutGetResult first = coordinator.layoutGet(
        makeGetRequest("writer-a", file, Range{0, 512}, IoMode::Rw, 10));
    CHECK_STATUS(first, NfsStatus::Ok);
    const StateId seq_one = first.layouts[0].state_id;
    const TokenId token = first.layouts[0].ds_token_id;
    CHECK_EQ(seq_one.seqid, uint32_t{1});

    LayoutCommitResult commit_one = coordinator.layoutCommit(
        LayoutCommitRequest{"writer-a", file, seq_one, 300, TokenId{}, 11});
    CHECK_STATUS(commit_one, NfsStatus::Ok);
    CHECK_EQ(commit_one.previous_size, uint64_t{128});
    CHECK_EQ(commit_one.file_size, uint64_t{300});

    LayoutCommitResult out_of_order_commit = coordinator.layoutCommit(
        LayoutCommitRequest{"writer-a", file, seq_one, 250, TokenId{}, 12});
    CHECK_STATUS(out_of_order_commit, NfsStatus::Ok);
    CHECK_EQ(out_of_order_commit.file_size, uint64_t{300});

    LayoutGetResult second = coordinator.layoutGet(makeGetRequest(
        "writer-a", file, Range{0, 512}, IoMode::Rw, 13, false, seq_one));
    CHECK_STATUS(second, NfsStatus::Ok);
    const StateId seq_two = second.layouts[0].state_id;
    CHECK(seq_one.seqid < seq_two.seqid);
    CHECK_EQ(seq_two.seqid, uint32_t{2});

    LayoutCommitResult old_state_commit = coordinator.layoutCommit(
        LayoutCommitRequest{"writer-a", file, seq_one, 500, TokenId{}, 14});
    CHECK_STATUS(old_state_commit, NfsStatus::OldStateid);

    StateId future_state = seq_two;
    future_state.seqid = 999;
    LayoutCommitResult future_commit = coordinator.layoutCommit(
        LayoutCommitRequest{"writer-a", file, future_state, 600, TokenId{}, 15});
    CHECK_STATUS(future_commit, NfsStatus::BadStateid);

    StateId wrong_other = seq_two;
    wrong_other.other.fill(0);
    wrong_other.other[0] = 1;
    LayoutCommitResult wrong_other_commit = coordinator.layoutCommit(
        LayoutCommitRequest{"writer-a", file, wrong_other, 600, TokenId{}, 16});
    CHECK_STATUS(wrong_other_commit, NfsStatus::BadStateid);

    LayoutCommitResult current_commit = coordinator.layoutCommit(
        LayoutCommitRequest{"writer-a", file, seq_two, 600, token, 17});
    CHECK_STATUS(current_commit, NfsStatus::Ok);
    CHECK_EQ(current_commit.file_size, uint64_t{600});
    CHECK_EQ(coordinator.fileSize(file), uint64_t{600});
    CHECK_EQ(coordinator.commits().size(), std::size_t{3});

    const FileHandle read_commit_file = "read-commit.bin";
    coordinator.registerFile(read_commit_file, 256);
    LayoutGetResult reader = coordinator.layoutGet(
        makeGetRequest("reader-b", read_commit_file, Range{0, 64}, IoMode::Read, 18));
    CHECK_STATUS(reader, NfsStatus::Ok);
    LayoutCommitResult read_commit = coordinator.layoutCommit(
        LayoutCommitRequest{"reader-b", read_commit_file, reader.layouts[0].state_id, 100,
                            reader.layouts[0].ds_token_id, 19});
    CHECK_EQ(read_commit.status, NfsStatus::InvalidArgument);
}

void testConflictRecallPartialReturnAndRetry() {
    const FileHandle file = "cross-client.bin";
    PnfsLayoutCoordinator coordinator(Config{5000});
    coordinator.registerFile(file, 1024);

    LayoutGetResult a_get = coordinator.layoutGet(
        makeGetRequest("client-a", file, Range{0, 1000}, IoMode::Rw, 10));
    CHECK_STATUS(a_get, NfsStatus::Ok);
    const StateId a_state = a_get.layouts[0].state_id;
    const TokenId a_token = a_get.layouts[0].ds_token_id;

    LayoutGetResult b_first = coordinator.layoutGet(
        makeGetRequest("client-b", file, Range{400, 200}, IoMode::Rw, 20));
    CHECK_STATUS(b_first, NfsStatus::RecallConflict);
    CHECK_EQ(b_first.callbacks.size(), std::size_t{1});
    const LayoutRecallEvent recall_event = b_first.callbacks.front();
    CHECK_EQ(recall_event.client_id, ClientId{"client-a"});
    CHECK_EQ(recall_event.range.offset, uint64_t{400});
    CHECK_EQ(recall_event.range.length, uint64_t{200});
    CHECK_EQ(recall_event.state_id.seqid, uint32_t{2});
    CHECK_EQ(recall_event.target_state_id.seqid, a_state.seqid);

    LayoutGetRequest pre_recall_inflight = makeGetRequest(
        "client-a", file, Range{400, 200}, IoMode::Rw, 21, false, a_state);
    CHECK_EQ(coordinator.layoutGet(pre_recall_inflight).status,
             NfsStatus::RecallConflict);

    LayoutGetRequest post_callback_waiting_return = makeGetRequest(
        "client-a", file, Range{400, 200}, IoMode::Rw, 22, false,
        recall_event.state_id);
    CHECK_EQ(coordinator.layoutGet(post_callback_waiting_return).status,
             NfsStatus::RecallConflict);

    CHECK_EQ(coordinator.drainCallbackEvents().size(), std::size_t{1});

    CHECK_EQ(coordinator.deliverCallback(recall_event.recall_id, 30), NfsStatus::Ok);
    const auto recall_record = coordinator.recall(recall_event.recall_id);
    CHECK(recall_record.has_value());
    CHECK_EQ(recall_record->state, RecallState::Delivered);

    LayoutReturnResult a_return = coordinator.layoutReturn(makeReturnRequest(
        "client-a", file, recall_event.state_id, true, recall_event.range, 40,
        recall_event.recall_id));
    CHECK_STATUS(a_return, NfsStatus::Ok);
    CHECK_EQ(a_return.completed_recall_id, recall_event.recall_id);
    CHECK_EQ(a_return.remaining.size(), std::size_t{2});
    CHECK(hasRange(a_return.remaining, 0, 400, IoMode::Rw));
    CHECK(hasRange(a_return.remaining, 600, 400, IoMode::Rw));

    const auto completed_record = coordinator.recall(recall_event.recall_id);
    CHECK(completed_record.has_value());
    CHECK_EQ(completed_record->state, RecallState::Completed);

    LayoutReturnResult duplicate_return = coordinator.layoutReturn(makeReturnRequest(
        "client-a", file, recall_event.state_id, true, recall_event.range, 41,
        recall_event.recall_id));
    CHECK_EQ(duplicate_return.status, NfsStatus::NoMatchingLayout);

    LayoutGetResult b_retry = coordinator.layoutGet(
        makeGetRequest("client-b", file, Range{400, 200}, IoMode::Rw, 50));
    CHECK_STATUS(b_retry, NfsStatus::Ok);
    CHECK_EQ(b_retry.layouts.size(), std::size_t{1});
    CHECK(hasRange(b_retry.layouts, 400, 200, IoMode::Rw));
    CHECK_EQ(b_retry.layouts[0].state_id.seqid, uint32_t{1});

    const auto a_token_record = coordinator.token(a_token);
    CHECK(a_token_record.has_value());
    CHECK(a_token_record->valid);
    checkInvariants(coordinator);
}

void testReadReadCoexistenceAndMigration() {
    const FileHandle shared_read = "shared-read.bin";
    const FileHandle migration_file = "migration.bin";
    PnfsLayoutCoordinator coordinator(Config{5000});
    coordinator.registerFile(shared_read, 1024);
    coordinator.registerFile(migration_file, 1024);

    LayoutGetResult reader_a = coordinator.layoutGet(
        makeGetRequest("read-a", shared_read, Range{0, 100}, IoMode::Read, 10));
    CHECK_STATUS(reader_a, NfsStatus::Ok);
    LayoutGetResult reader_b = coordinator.layoutGet(
        makeGetRequest("read-b", shared_read, Range{20, 80}, IoMode::Read, 11));
    CHECK_STATUS(reader_b, NfsStatus::Ok);
    CHECK(reader_b.callbacks.empty());
    CHECK_EQ(coordinator.layoutsForFile(shared_read).size(), std::size_t{2});

    LayoutGetResult migration_owner = coordinator.layoutGet(
        makeGetRequest("migration-client", migration_file, Range{0, 200}, IoMode::Rw, 10));
    CHECK_STATUS(migration_owner, NfsStatus::Ok);
    const StateId owner_state = migration_owner.layouts[0].state_id;

    LayoutRecallRequest migration_request;
    migration_request.client_id = "migration-client";
    migration_request.file_handle = migration_file;
    migration_request.mode = IoMode::Any;
    migration_request.range = Range{50, 100};
    migration_request.reason = "strip-migration";
    migration_request.now_ms = 20;
    RecallOutcome migration = coordinator.requestLayoutRecall(migration_request);
    CHECK_EQ(migration.status, NfsStatus::Ok);
    CHECK_EQ(migration.callbacks.size(), std::size_t{1});
    CHECK_EQ(migration.callbacks.front().reason, std::string{"strip-migration"});
    CHECK_EQ(migration.callbacks.front().range.offset, uint64_t{50});

    CHECK_EQ(coordinator.deliverCallback(migration.callbacks.front().recall_id, 21),
             NfsStatus::Ok);
    LayoutReturnResult migrated_return = coordinator.layoutReturn(makeReturnRequest(
        "migration-client", migration_file, migration.callbacks.front().state_id, true,
        migration.callbacks.front().range, 22, migration.callbacks.front().recall_id));
    CHECK_STATUS(migrated_return, NfsStatus::Ok);
    CHECK(hasRange(migrated_return.remaining, 0, 50, IoMode::Rw));
    CHECK(hasRange(migrated_return.remaining, 150, 50, IoMode::Rw));
    CHECK_EQ(owner_state.seqid, uint32_t{1});
    checkInvariants(coordinator);
}

void testSameClientReadWriteUpgrade() {
    const FileHandle file = "same-client-modes.bin";
    PnfsLayoutCoordinator coordinator(Config{5000});
    coordinator.registerFile(file, 0);

    LayoutGetResult read_layout = coordinator.layoutGet(
        makeGetRequest("same-client", file, Range{0, 100}, IoMode::Read, 10));
    CHECK_STATUS(read_layout, NfsStatus::Ok);
    const StateId read_state = read_layout.layouts[0].state_id;

    LayoutGetResult rw_layout = coordinator.layoutGet(makeGetRequest(
        "same-client", file, Range{50, 50}, IoMode::Rw, 20, false, read_state));
    CHECK_STATUS(rw_layout, NfsStatus::Ok);
    CHECK_EQ(rw_layout.layouts.size(), std::size_t{1});
    CHECK_EQ(rw_layout.layouts[0].mode, IoMode::Rw);

    const std::vector<LayoutSegment> mixed = coordinator.layouts("same-client", file);
    CHECK_EQ(mixed.size(), std::size_t{2});
    CHECK(hasRange(mixed, 0, 50, IoMode::Read));
    CHECK(hasRange(mixed, 50, 50, IoMode::Rw));

    LayoutCommitResult first_commit = coordinator.layoutCommit(
        LayoutCommitRequest{"same-client", file, rw_layout.layouts[0].state_id, 100,
                            rw_layout.layouts[0].ds_token_id, 21});
    CHECK_STATUS(first_commit, NfsStatus::Ok);
    CHECK_EQ(coordinator.fileSize(file), uint64_t{100});

    LayoutGetResult covered_read = coordinator.layoutGet(makeGetRequest(
        "same-client", file, Range{50, 50}, IoMode::Read, 30, false,
        rw_layout.layouts[0].state_id));
    CHECK_STATUS(covered_read, NfsStatus::Ok);
    CHECK_EQ(covered_read.layouts.size(), std::size_t{1});
    CHECK_EQ(covered_read.layouts[0].mode, IoMode::Rw);

    LayoutCommitResult second_commit = coordinator.layoutCommit(
        LayoutCommitRequest{"same-client", file, covered_read.layouts[0].state_id, 120,
                            covered_read.layouts[0].ds_token_id, 31});
    CHECK_STATUS(second_commit, NfsStatus::Ok);
    CHECK_EQ(coordinator.fileSize(file), uint64_t{120});
    checkInvariants(coordinator);
}

void testRecallTimeoutFenceAndDisconnect() {
    const FileHandle file = "fence.bin";
    PnfsLayoutCoordinator coordinator(Config{1000});
    coordinator.registerFile(file, 1024);

    LayoutGetResult a_get = coordinator.layoutGet(
        makeGetRequest("fence-a", file, Range{0, 100}, IoMode::Rw, 10));
    CHECK_STATUS(a_get, NfsStatus::Ok);
    const StateId a_state = a_get.layouts[0].state_id;
    const TokenId a_token = a_get.layouts[0].ds_token_id;

    LayoutGetResult b_get = coordinator.layoutGet(
        makeGetRequest("fence-b", file, Range{40, 20}, IoMode::Rw, 20));
    CHECK_STATUS(b_get, NfsStatus::RecallConflict);
    const uint64_t recall_id = b_get.callbacks.front().recall_id;

    CHECK_EQ(coordinator.expireRecalls(1000), uint64_t{0});
    CHECK_EQ(coordinator.expireRecalls(1020), uint64_t{1});
    CHECK(coordinator.isClientFenced("fence-a"));

    const std::vector<FenceEvent> fence_events = coordinator.fenceEvents();
    CHECK_EQ(fence_events.size(), std::size_t{1});
    CHECK_EQ(fence_events.front().client_id, ClientId{"fence-a"});
    CHECK_EQ(fence_events.front().recall_id, recall_id);
    CHECK(std::find(fence_events.front().revoked_token_ids.begin(),
                    fence_events.front().revoked_token_ids.end(),
                    a_token) != fence_events.front().revoked_token_ids.end());

    const auto token = coordinator.token(a_token);
    CHECK(token.has_value());
    CHECK(!token->valid);
    CHECK(coordinator.layouts("fence-a", file).empty());
    const auto recall = coordinator.recall(recall_id);
    CHECK(recall.has_value());
    CHECK_EQ(recall->state, RecallState::Fenced);

    LayoutGetResult fenced_get = coordinator.layoutGet(
        makeGetRequest("fence-a", file, Range{0, 10}, IoMode::Read, 1100));
    CHECK_EQ(fenced_get.status, NfsStatus::Expired);
    LayoutCommitResult fenced_commit = coordinator.layoutCommit(
        LayoutCommitRequest{"fence-a", file, a_state, 100, a_token, 1100});
    CHECK_EQ(fenced_commit.status, NfsStatus::Expired);
    LayoutReturnResult fenced_return = coordinator.layoutReturn(
        makeReturnRequest("fence-a", file, a_state, false, Range{}, 1100));
    CHECK_EQ(fenced_return.status, NfsStatus::Expired);

    LayoutGetResult b_retry = coordinator.layoutGet(
        makeGetRequest("fence-b", file, Range{40, 20}, IoMode::Rw, 1101));
    CHECK_STATUS(b_retry, NfsStatus::Ok);
    checkInvariants(coordinator);

    const FileHandle disconnect_file = "disconnect.bin";
    coordinator.registerFile(disconnect_file, 512);
    LayoutGetResult disconnected_get = coordinator.layoutGet(
        makeGetRequest("disconnect-a", disconnect_file, Range{0, 80}, IoMode::Read, 10));
    CHECK_STATUS(disconnected_get, NfsStatus::Ok);
    const TokenId disconnect_token = disconnected_get.layouts[0].ds_token_id;
    LayoutGetResult conflict_for_disconnect = coordinator.layoutGet(
        makeGetRequest("disconnect-b", disconnect_file, Range{20, 20}, IoMode::Rw, 20));
    CHECK_EQ(conflict_for_disconnect.status, NfsStatus::RecallConflict);
    const uint64_t disconnect_recall = conflict_for_disconnect.callbacks.front().recall_id;

    FenceResult disconnect =
        coordinator.disconnectClient("disconnect-a", 500, "tcp-connection-reset");
    CHECK_STATUS(disconnect, NfsStatus::Ok);
    CHECK(disconnect.event.has_value());
    CHECK(coordinator.isClientFenced("disconnect-a"));
    CHECK(coordinator.layouts("disconnect-a", disconnect_file).empty());
    CHECK(!coordinator.token(disconnect_token)->valid);
    CHECK_EQ(coordinator.recall(disconnect_recall)->state, RecallState::Fenced);
}

void testForgetfulClientReconciliation() {
    const FileHandle file = "forgetful.bin";
    PnfsLayoutCoordinator coordinator(Config{5000});
    coordinator.registerFile(file, 1024);

    LayoutGetResult a_get = coordinator.layoutGet(
        makeGetRequest("forgetful-a", file, Range{400, 200}, IoMode::Rw, 10));
    CHECK_STATUS(a_get, NfsStatus::Ok);
    const TokenId a_token = a_get.layouts[0].ds_token_id;

    LayoutGetResult b_get = coordinator.layoutGet(
        makeGetRequest("forgetful-b", file, Range{400, 200}, IoMode::Rw, 20));
    CHECK_STATUS(b_get, NfsStatus::RecallConflict);
    const LayoutRecallEvent recall = b_get.callbacks.front();

    CHECK_EQ(coordinator.deliverCallback(recall.recall_id, 30), NfsStatus::Ok);
    CHECK_EQ(coordinator.reportCallbackResult(recall.recall_id,
                                              NfsStatus::NoMatchingLayout, 40),
             NfsStatus::Ok);

    const auto record = coordinator.recall(recall.recall_id);
    CHECK(record.has_value());
    CHECK_EQ(record->state, RecallState::Reconciled);
    CHECK(coordinator.layouts("forgetful-a", file).empty());
    const auto token = coordinator.token(a_token);
    CHECK(token.has_value());
    CHECK(!token->valid);

    LayoutGetResult b_retry = coordinator.layoutGet(
        makeGetRequest("forgetful-b", file, Range{400, 200}, IoMode::Rw, 50));
    CHECK_STATUS(b_retry, NfsStatus::Ok);
    checkInvariants(coordinator);
}

void runReorderedRacePermutation(const std::vector<int>& order) {
    const FileHandle file = "race-reorder.bin";
    PnfsLayoutCoordinator coordinator(Config{1000});
    coordinator.registerFile(file, 4096);

    LayoutGetResult a_get = coordinator.layoutGet(
        makeGetRequest("race-a", file, Range{0, 1000}, IoMode::Rw, 10));
    CHECK_STATUS(a_get, NfsStatus::Ok);
    const StateId a_old_state = a_get.layouts[0].state_id;
    const TokenId a_token = a_get.layouts[0].ds_token_id;

    auto makeBRequest = [](uint64_t now_ms) {
        return makeGetRequest("race-b", "race-reorder.bin", Range{400, 200},
                              IoMode::Rw, now_ms);
    };

    LayoutGetResult b_first = coordinator.layoutGet(makeBRequest(20));
    CHECK_STATUS(b_first, NfsStatus::RecallConflict);
    CHECK_EQ(b_first.callbacks.size(), std::size_t{1});
    const LayoutRecallEvent recall = b_first.callbacks.front();
    const uint64_t recall_id = recall.recall_id;
    coordinator.drainCallbackEvents();

    std::vector<std::function<void()>> events;
    events.emplace_back([&]() {
        CHECK_EQ(coordinator.deliverCallback(recall_id, 30), NfsStatus::Ok);
        checkInvariants(coordinator);
    });

    events.emplace_back([&]() {
        LayoutGetRequest old_inflight = makeGetRequest(
            "race-a", file, Range{400, 200}, IoMode::Rw, 30, false, a_old_state);
        LayoutGetResult result = coordinator.layoutGet(old_inflight);
        CHECK(result.status == NfsStatus::RecallConflict ||
              result.status == NfsStatus::OldStateid ||
              result.status == NfsStatus::Expired);
        checkInvariants(coordinator);
    });

    events.emplace_back([&]() {
        LayoutReturnResult result = coordinator.layoutReturn(makeReturnRequest(
            "race-a", file, recall.state_id, true, recall.range, 40, recall_id));
        CHECK(result.status == NfsStatus::Ok ||
              result.status == NfsStatus::NoMatchingLayout ||
              result.status == NfsStatus::Expired);
        checkInvariants(coordinator);
    });

    events.emplace_back([&]() {
        const uint64_t timed_out = coordinator.expireRecalls(10000);
        CHECK(timed_out <= uint64_t{1});
        checkInvariants(coordinator);
    });

    events.emplace_back([&]() {
        LayoutGetResult retry = coordinator.layoutGet(makeBRequest(200));
        CHECK(retry.status == NfsStatus::Ok ||
              retry.status == NfsStatus::RecallConflict);
        checkInvariants(coordinator);
    });

    for (int event_index : order) {
        CHECK(event_index >= 0 && event_index < static_cast<int>(events.size()));
        events[static_cast<std::size_t>(event_index)]();
    }

    coordinator.expireRecalls(10000);
    LayoutGetResult final_b = coordinator.layoutGet(makeBRequest(10001));
    CHECK_STATUS(final_b, NfsStatus::Ok);
    CHECK_EQ(final_b.layouts.size(), std::size_t{1});
    CHECK(hasRange(final_b.layouts, 400, 200, IoMode::Rw));
    checkInvariants(coordinator);

    const auto final_recall = coordinator.recall(recall_id);
    CHECK(final_recall.has_value());
    if (coordinator.isClientFenced("race-a")) {
        CHECK_EQ(final_recall->state, RecallState::Fenced);
        CHECK(coordinator.layouts("race-a", file).empty());
        const auto token = coordinator.token(a_token);
        CHECK(token.has_value());
        CHECK(!token->valid);
    } else {
        CHECK_EQ(final_recall->state, RecallState::Completed);
        const std::vector<LayoutSegment> a_layouts = coordinator.layouts("race-a", file);
        CHECK_EQ(a_layouts.size(), std::size_t{2});
        CHECK(hasRange(a_layouts, 0, 400, IoMode::Rw));
        CHECK(hasRange(a_layouts, 600, 400, IoMode::Rw));
        const auto token = coordinator.token(a_token);
        CHECK(token.has_value());
        CHECK(token->valid);
    }
}

void testReorderedRaceMatrix() {
    std::vector<int> order = {0, 1, 2, 3, 4};
    uint64_t permutation_count = 0;
    do {
        runReorderedRacePermutation(order);
        ++permutation_count;
    } while (std::next_permutation(order.begin(), order.end()));
    CHECK_EQ(permutation_count, uint64_t{120});

    std::mt19937 rng(0x5eed1234U);
    for (uint64_t seed = 0; seed < 64; ++seed) {
        std::vector<int> shuffled = {0, 1, 2, 3, 4};
        std::shuffle(shuffled.begin(), shuffled.end(), rng);
        runReorderedRacePermutation(shuffled);
    }
}

} // namespace

int main() {
    testIntervalPrimitives();
    testMergePartialReturnAndClose();
    testSeqidBarrierAndCommit();
    testConflictRecallPartialReturnAndRetry();
    testReadReadCoexistenceAndMigration();
    testSameClientReadWriteUpgrade();
    testRecallTimeoutFenceAndDisconnect();
    testForgetfulClientReconciliation();
    testReorderedRaceMatrix();

    std::cout << "pnfs layout tests: " << g_check_count << " checks, "
              << g_failure_count << " failures\n";
    return g_failure_count == 0 ? 0 : 1;
}
