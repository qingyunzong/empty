#include "vmig/workload.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace vmig {

namespace {

std::uint64_t nextRandom(std::uint64_t& state) {
    state += UINT64_C(0x9E3779B97F4A7C15);
    std::uint64_t value = state;
    value ^= value >> 30U;
    value *= UINT64_C(0xBF58476D1CE4E5B9);
    value ^= value >> 27U;
    value *= UINT64_C(0x94D049BB133111EB);
    value ^= value >> 31U;
    return value;
}

} // namespace

ConcurrentGuestWriter::ConcurrentGuestWriter(
    GuestMemory& memory,
    DirtyBitmapDoubleBuffer& dirty_bitmap,
    ThrottleGate* throttle,
    GuestWriterConfig config)
    : memory_(memory),
      dirty_bitmap_(dirty_bitmap),
      throttle_(throttle),
      config_(std::move(config)),
      running_(false),
      write_count_(0) {
    if (config_.thread_count == 0U) {
        throw std::invalid_argument("guest writer requires at least one thread");
    }
}

ConcurrentGuestWriter::~ConcurrentGuestWriter() {
    stop();
}

void ConcurrentGuestWriter::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    threads_.reserve(config_.thread_count);
    for (std::size_t index = 0; index < config_.thread_count; ++index) {
        threads_.emplace_back([this, index]() { worker(index); });
    }
}

void ConcurrentGuestWriter::stop() {
    running_.store(false, std::memory_order_release);
    if (throttle_ != nullptr) {
        throttle_->interrupt();
    }
    for (std::thread& thread : threads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    threads_.clear();
}

void ConcurrentGuestWriter::writePageRecord(
    PageId page, std::uint64_t sequence, std::uint64_t& random_state) {
    const std::size_t page_size = memory_.pageSize();
    const std::size_t payload_size = std::min<std::size_t>(64U, page_size);

    std::array<std::uint8_t, 64> payload{};
    std::uint64_t word = nextRandom(random_state) ^
                         (sequence * UINT64_C(0x9E3779B97F4A7C15));
    std::memcpy(payload.data(), &word, sizeof(word));
    for (std::size_t i = sizeof(word); i < payload_size; ++i) {
        payload[i] = static_cast<std::uint8_t>(nextRandom(random_state) & 0xFFU);
    }

    std::size_t offset = 0;
    if (page_size > payload_size) {
        offset = static_cast<std::size_t>(
            nextRandom(random_state) % (page_size - payload_size + 1U));
    }

    memory_.writeBytes(page, offset, payload.data(), payload_size);
    dirty_bitmap_.markDirty(page);
}

void ConcurrentGuestWriter::worker(std::size_t thread_index) {
    std::uint64_t random_state =
        config_.seed + static_cast<std::uint64_t>(thread_index + 1U) *
                           UINT64_C(0xD1B54A32D192ED03);
    std::uint64_t sequence = 0;
    std::uint64_t shard_rounds = 0;

    const std::size_t total_pages = memory_.pageCount();
    std::size_t write_limit = total_pages;
    if (config_.written_page_limit != 0U) {
        write_limit = std::min(write_limit,
                               static_cast<std::size_t>(config_.written_page_limit));
    }
    const std::size_t hot_page_count =
        std::min(config_.hot_page_count, write_limit);

    while (running_.load(std::memory_order_acquire)) {
        bool reached_round_limit = false;

        for (std::size_t page_index = thread_index; page_index < write_limit;
             page_index += config_.thread_count) {
            if (!running_.load(std::memory_order_acquire)) {
                break;
            }

            const PageId page = static_cast<PageId>(page_index);
            writePageRecord(page, sequence++, random_state);
            write_count_.fetch_add(1U, std::memory_order_relaxed);

            if (hot_page_count > 0U) {
                const PageId hot_page = static_cast<PageId>(
                    nextRandom(random_state) % static_cast<std::uint64_t>(hot_page_count));
                writePageRecord(hot_page, sequence++, random_state);
                write_count_.fetch_add(1U, std::memory_order_relaxed);
            }

            if (throttle_ != nullptr) {
                throttle_->pace();
            }

            ++shard_rounds;
            if (config_.shard_rounds_per_thread != 0U &&
                shard_rounds >= config_.shard_rounds_per_thread) {
                reached_round_limit = true;
                break;
            }
        }

        if (reached_round_limit) {
            break;
        }
    }
}

ConcurrentPageFaultGenerator::ConcurrentPageFaultGenerator(
    PostCopyScheduler& scheduler,
    const TargetMemory& target,
    FaultWorkloadConfig config)
    : scheduler_(scheduler),
      config_(std::move(config)),
      page_count_(target.memory().pageCount()),
      successful_faults_(0),
      timed_out_faults_(0) {
    if (config_.thread_count == 0U) {
        throw std::invalid_argument("fault generator requires at least one thread");
    }
    if (config_.last_page == 0U) {
        config_.last_page = static_cast<PageId>(page_count_);
    }
    if (static_cast<std::size_t>(config_.first_page) >= page_count_ ||
        static_cast<std::size_t>(config_.last_page) > page_count_ ||
        config_.first_page >= config_.last_page) {
        throw std::invalid_argument("fault page range is invalid");
    }
}

ConcurrentPageFaultGenerator::~ConcurrentPageFaultGenerator() {
    join();
}

void ConcurrentPageFaultGenerator::start() {
    threads_.reserve(config_.thread_count);
    for (std::size_t index = 0; index < config_.thread_count; ++index) {
        threads_.emplace_back([this, index]() { worker(index); });
    }
}

void ConcurrentPageFaultGenerator::join() {
    for (std::thread& thread : threads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    threads_.clear();
}

void ConcurrentPageFaultGenerator::worker(std::size_t thread_index) {
    std::uint64_t random_state =
        config_.seed + static_cast<std::uint64_t>(thread_index + 1U) *
                           UINT64_C(0x94D049BB133111EB);
    const std::uint64_t page_span =
        static_cast<std::uint64_t>(config_.last_page - config_.first_page);

    if (config_.start_gate != nullptr) {
        while (!config_.start_gate->load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }

    for (std::uint64_t request_index = 0;
         request_index < config_.requests_per_thread; ++request_index) {
        const PageId page = config_.first_page +
            static_cast<PageId>(nextRandom(random_state) % page_span);
        if (scheduler_.requestFault(page, config_.fault_timeout)) {
            successful_faults_.fetch_add(1U, std::memory_order_relaxed);
        } else {
            timed_out_faults_.fetch_add(1U, std::memory_order_relaxed);
        }
    }
}

} // namespace vmig
