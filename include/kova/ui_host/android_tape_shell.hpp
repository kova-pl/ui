#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "kova/pal/kova_android_tape_wire.h"

namespace kova::ui_host {

struct AndroidTapeTelemetry {
    uint64_t submitted_frames = 0;
    uint64_t rejected_tapes   = 0;
    uint64_t wake_signals     = 0;
    uint64_t pushed_inputs    = 0;
    uint64_t polled_inputs    = 0;
    size_t   last_tape_bytes  = 0;
    uint32_t last_op_count    = 0;
};

struct AndroidInputRecord {
    kova_kai1_packet_t packet{};
    std::string        utf8;
};

/**
 * Portable C++20 host shell for Android KRT1 whole-frame RenderTape transport
 * and KAI1 input event queueing.
 *
 * - Compiles cleanly on Windows/Linux/macOS/Android (zero Android SDK deps in header).
 * - Uses immutable shared_ptr tape snapshots for zero-copy, race-free JNI DirectByteBuffer reads.
 * - Demand-driven dirty flag triggers wake callbacks only on clean -> dirty transitions (0% idle CPU).
 */
class AndroidTapeShell {
public:
    using WakeCallback = std::function<void()>;
    static constexpr size_t kMaxInputQueueDepth = 4096;

    AndroidTapeShell() = default;
    ~AndroidTapeShell() = default;

    AndroidTapeShell(const AndroidTapeShell&) = delete;
    AndroidTapeShell& operator=(const AndroidTapeShell&) = delete;

    /** Validates and atomically publishes a KRT1 frame. Returns false on wire validation error. */
    bool submit_tape(const uint8_t* data, size_t len);

    /** Convenience overload for span/vector callers. */
    bool submit_tape(std::span<const uint8_t> bytes) {
        return submit_tape(bytes.data(), bytes.size());
    }

    /** Returns the latest immutable KRT1 tape snapshot (empty shared_ptr before first submit). */
    std::shared_ptr<const std::vector<uint8_t>> acquire_latest_tape() const;

    /**
     * Pins the latest tape snapshot for a single JNI DirectByteBuffer consumer on the UI thread
     * and returns its raw view. The backing storage stays alive until the next call or destroy.
     */
    std::span<const uint8_t> acquire_pinned_tape_view();

    /** Marks the shell dirty; invokes wake callback only if transitioning from clean to dirty. */
    void mark_dirty();

    /** Atomically consumes the dirty flag. Returns true if work was pending. */
    bool consume_dirty() noexcept {
        return dirty_.exchange(false, std::memory_order_acq_rel);
    }

    bool is_dirty() const noexcept {
        return dirty_.load(std::memory_order_acquire);
    }

    /** Validates a KAI1 packet and enqueues it in FIFO order. Returns false if malformed or full. */
    bool push_input(const uint8_t* data, size_t len);

    /** Dequeues the oldest KAI1 packet in FIFO order. Returns false if the queue is empty. */
    bool poll_input(kova_kai1_packet_t& out_pkt, std::string& out_utf8);

    size_t pending_input_count() const;

    void set_lifecycle(int32_t state) noexcept {
        lifecycle_state_.store(state, std::memory_order_release);
    }

    int32_t lifecycle() const noexcept {
        return lifecycle_state_.load(std::memory_order_acquire);
    }

    void set_wake_callback(WakeCallback cb);

    /** Returns a snapshot of shell counters for diagnostics and tests. */
    AndroidTapeTelemetry telemetry() const;

    /** Submits the frozen 155-byte GOLDEN_KRT1_V1 verification frame. */
    bool submit_demo_golden_tape();

    /** Builds the frozen 155-byte GOLDEN_KRT1_V1 byte sequence. */
    static std::vector<uint8_t> build_golden_krt1();

private:
    void notify_wake_if_clean_to_dirty(bool was_dirty);

    mutable std::mutex tape_mutex_;
    std::shared_ptr<const std::vector<uint8_t>> latest_tape_;
    std::shared_ptr<const std::vector<uint8_t>> jni_pinned_tape_;
    uint64_t submitted_frames_ = 0;
    uint64_t rejected_tapes_   = 0;
    size_t   last_tape_bytes_  = 0;
    uint32_t last_op_count_    = 0;

    mutable std::mutex input_mutex_;
    std::deque<AndroidInputRecord> input_queue_;
    uint64_t pushed_inputs_ = 0;
    uint64_t polled_inputs_ = 0;

    mutable std::mutex wake_mutex_;
    WakeCallback wake_callback_;
    std::atomic<uint64_t> wake_signals_{0};
    std::atomic<bool> dirty_{false};
    std::atomic<int32_t> lifecycle_state_{KOVA_KAI_LIFE_PAUSE};
};

} // namespace kova::ui_host
