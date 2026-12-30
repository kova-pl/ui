#include "kova/ui_host/android_tape_shell.hpp"

#include <cstring>
#include <utility>

#ifdef __ANDROID__
#include <android/choreographer.h>
#include <android/log.h>
#include <jni.h>
#endif

namespace kova::ui_host {

namespace {

inline void append_u8(std::vector<uint8_t>& out, uint8_t v) {
    out.push_back(v);
}

inline void append_u16_le(std::vector<uint8_t>& out, uint16_t v) {
    uint8_t b[2];
    kova_wire_write_u16_le(b, v);
    out.insert(out.end(), b, b + 2);
}

inline void append_u32_le(std::vector<uint8_t>& out, uint32_t v) {
    uint8_t b[4];
    kova_wire_write_u32_le(b, v);
    out.insert(out.end(), b, b + 4);
}

inline void append_f32_le(std::vector<uint8_t>& out, float v) {
    uint8_t b[4];
    kova_wire_write_f32_le(b, v);
    out.insert(out.end(), b, b + 4);
}

inline void append_cmd_header(std::vector<uint8_t>& out, uint8_t op, uint8_t flags,
                              uint16_t payload_len) {
    append_u8(out, op);
    append_u8(out, flags);
    append_u16_le(out, payload_len);
}

} // namespace

std::vector<uint8_t> AndroidTapeShell::build_golden_krt1() {
    // "你好 Kova" in UTF-8 (11 bytes): E4 BD A0 E5 A5 BD 20 4B 6F 76 61
    static constexpr uint8_t kUtf8Text[] = {
        0xE4u, 0xBDu, 0xA0u, 0xE5u, 0xA5u, 0xBDu,
        0x20u, 0x4Bu, 0x6Fu, 0x76u, 0x61u,
    };
    constexpr uint16_t kUtf8Len = static_cast<uint16_t>(sizeof(kUtf8Text));
    constexpr uint32_t kPayloadBytes = 32u + 32u + 4u + 12u + (4u + 24u + kUtf8Len) + 4u; // 123

    std::vector<uint8_t> buf;
    buf.reserve(KOVA_KRT1_HEADER_SIZE + kPayloadBytes);

    uint8_t hdr_bytes[KOVA_KRT1_HEADER_SIZE];
    kova_krt1_header_t hdr{};
    hdr.magic         = KOVA_KRT1_MAGIC;
    hdr.version       = KOVA_KRT1_VERSION;
    hdr.flags         = static_cast<uint16_t>(KOVA_KRT_FLAG_DARK_MODE | KOVA_KRT_FLAG_EDGE_TO_EDGE);
    hdr.op_count      = 6u;
    hdr.payload_bytes = kPayloadBytes;
    hdr.viewport_w_dp = 412.0f;
    hdr.viewport_h_dp = 915.0f;
    hdr.density       = 3.0f;
    hdr.clear_rgba    = 0x09090BFFu;
    kova_krt1_write_header(hdr_bytes, &hdr);
    buf.insert(buf.end(), hdr_bytes, hdr_bytes + sizeof(hdr_bytes));

    // 1. DRAW_RRECT(16, 60, 380, 120, 12, 0x18181BFF, 0, flags=0)
    append_cmd_header(buf, KOVA_KRT_OP_DRAW_RRECT, 0u, 28u);
    append_f32_le(buf, 16.0f);
    append_f32_le(buf, 60.0f);
    append_f32_le(buf, 380.0f);
    append_f32_le(buf, 120.0f);
    append_f32_le(buf, 12.0f);
    append_u32_le(buf, 0x18181BFFu);
    append_f32_le(buf, 0.0f);

    // 2. BACKDROP_BLUR(16, 200, 380, 64, 16, 12.0, 0x141418CC)
    append_cmd_header(buf, KOVA_KRT_OP_BACKDROP_BLUR, 0u, 28u);
    append_f32_le(buf, 16.0f);
    append_f32_le(buf, 200.0f);
    append_f32_le(buf, 380.0f);
    append_f32_le(buf, 64.0f);
    append_f32_le(buf, 16.0f);
    append_f32_le(buf, 12.0f);
    append_u32_le(buf, 0x141418CCu);

    // 3. SAVE()
    append_cmd_header(buf, KOVA_KRT_OP_SAVE, 0u, 0u);

    // 4. TRANSLATE(24, 96)
    append_cmd_header(buf, KOVA_KRT_OP_TRANSLATE, 0u, 8u);
    append_f32_le(buf, 24.0f);
    append_f32_le(buf, 96.0f);

    // 5. DRAW_TEXT(0, 0, 340, 16.0, 0xFAFAFAFF, weight=600, utf8="你好 Kova", flags=0)
    append_cmd_header(buf, KOVA_KRT_OP_DRAW_TEXT, 0u, static_cast<uint16_t>(24u + kUtf8Len));
    append_f32_le(buf, 0.0f);
    append_f32_le(buf, 0.0f);
    append_f32_le(buf, 340.0f);
    append_f32_le(buf, 16.0f);
    append_u32_le(buf, 0xFAFAFAFFu);
    append_u16_le(buf, 600u);
    append_u16_le(buf, kUtf8Len);
    buf.insert(buf.end(), kUtf8Text, kUtf8Text + kUtf8Len);

    // 6. RESTORE()
    append_cmd_header(buf, KOVA_KRT_OP_RESTORE, 0u, 0u);

    return buf;
}

bool AndroidTapeShell::submit_tape(const uint8_t* data, size_t len) {
    uint32_t op_count = 0;
    if (!kova_krt1_validate(data, len, &op_count)) {
        std::lock_guard<std::mutex> lock(tape_mutex_);
        ++rejected_tapes_;
        return false;
    }

    auto snapshot = std::make_shared<std::vector<uint8_t>>(data, data + len);
    {
        std::lock_guard<std::mutex> lock(tape_mutex_);
        latest_tape_ = std::move(snapshot);
        ++submitted_frames_;
        last_tape_bytes_ = len;
        last_op_count_   = op_count;
    }

    const bool was_dirty = dirty_.exchange(true, std::memory_order_acq_rel);
    notify_wake_if_clean_to_dirty(was_dirty);
    return true;
}

std::shared_ptr<const std::vector<uint8_t>> AndroidTapeShell::acquire_latest_tape() const {
    std::lock_guard<std::mutex> lock(tape_mutex_);
    return latest_tape_;
}

std::span<const uint8_t> AndroidTapeShell::acquire_pinned_tape_view() {
    std::lock_guard<std::mutex> lock(tape_mutex_);
    jni_pinned_tape_ = latest_tape_;
    if (!jni_pinned_tape_ || jni_pinned_tape_->empty()) {
        return {};
    }
    return std::span<const uint8_t>(jni_pinned_tape_->data(), jni_pinned_tape_->size());
}

void AndroidTapeShell::mark_dirty() {
    const bool was_dirty = dirty_.exchange(true, std::memory_order_acq_rel);
    notify_wake_if_clean_to_dirty(was_dirty);
}

void AndroidTapeShell::notify_wake_if_clean_to_dirty(bool was_dirty) {
    if (was_dirty) {
        return;
    }
    WakeCallback cb;
    {
        std::lock_guard<std::mutex> lock(wake_mutex_);
        cb = wake_callback_;
    }
    wake_signals_.fetch_add(1, std::memory_order_relaxed);
    if (cb) {
        cb();
    }
}

bool AndroidTapeShell::push_input(const uint8_t* data, size_t len) {
    kova_kai1_packet_t pkt{};
    const uint8_t* utf8_ptr = nullptr;
    if (!kova_kai1_read(data, len, &pkt, &utf8_ptr)) {
        return false;
    }

    AndroidInputRecord rec;
    rec.packet = pkt;
    if (pkt.utf8_len > 0 && utf8_ptr != nullptr) {
        rec.utf8.assign(reinterpret_cast<const char*>(utf8_ptr), pkt.utf8_len);
    }

    std::lock_guard<std::mutex> lock(input_mutex_);
    if (input_queue_.size() >= kMaxInputQueueDepth) {
        return false;
    }
    input_queue_.push_back(std::move(rec));
    ++pushed_inputs_;
    return true;
}

bool AndroidTapeShell::poll_input(kova_kai1_packet_t& out_pkt, std::string& out_utf8) {
    std::lock_guard<std::mutex> lock(input_mutex_);
    if (input_queue_.empty()) {
        return false;
    }
    AndroidInputRecord rec = std::move(input_queue_.front());
    input_queue_.pop_front();
    out_pkt  = rec.packet;
    out_utf8 = std::move(rec.utf8);
    ++polled_inputs_;
    return true;
}

size_t AndroidTapeShell::pending_input_count() const {
    std::lock_guard<std::mutex> lock(input_mutex_);
    return input_queue_.size();
}

void AndroidTapeShell::set_wake_callback(WakeCallback cb) {
    std::lock_guard<std::mutex> lock(wake_mutex_);
    wake_callback_ = std::move(cb);
}

AndroidTapeTelemetry AndroidTapeShell::telemetry() const {
    AndroidTapeTelemetry out{};
    {
        std::lock_guard<std::mutex> lock(tape_mutex_);
        out.submitted_frames = submitted_frames_;
        out.rejected_tapes   = rejected_tapes_;
        out.last_tape_bytes  = last_tape_bytes_;
        out.last_op_count    = last_op_count_;
    }
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        out.pushed_inputs = pushed_inputs_;
        out.polled_inputs = polled_inputs_;
    }
    out.wake_signals = wake_signals_.load(std::memory_order_relaxed);
    return out;
}

bool AndroidTapeShell::submit_demo_golden_tape() {
    auto golden = build_golden_krt1();
    return submit_tape(golden.data(), golden.size());
}

} // namespace kova::ui_host

#ifdef __ANDROID__
namespace {

constexpr const char* kLogTag = "KovaTapeShell";

struct AndroidShellContext {
    kova::ui_host::AndroidTapeShell shell;
    std::atomic<bool>                 choreographer_pending{false};
};

void on_choreographer_frame(int64_t /*frame_time_nanos*/, void* data) {
    auto* ctx = static_cast<AndroidShellContext*>(data);
    if (!ctx) {
        return;
    }
    ctx->choreographer_pending.store(false, std::memory_order_release);
    // Demand-driven only: do NOT re-post when clean (0% idle CPU).
    (void)ctx->shell.is_dirty();
}

void on_choreographer_frame_legacy(long /*frame_time_nanos*/, void* data) {
    on_choreographer_frame(static_cast<int64_t>(0), data);
}

void schedule_choreographer_if_needed(AndroidShellContext* ctx) {
    if (!ctx) {
        return;
    }
    if (ctx->choreographer_pending.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    AChoreographer* choreographer = AChoreographer_getInstance();
    if (!choreographer) {
        ctx->choreographer_pending.store(false, std::memory_order_release);
        return;
    }
    if (__builtin_available(android 29, *)) {
        AChoreographer_postFrameCallback64(choreographer, on_choreographer_frame, ctx);
    } else {
        AChoreographer_postFrameCallback(choreographer, on_choreographer_frame_legacy, ctx);
    }
}

AndroidShellContext* from_handle(jlong handle) {
    return reinterpret_cast<AndroidShellContext*>(static_cast<intptr_t>(handle));
}

} // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_org_kova_ui_KovaSurfaceView_nativeCreateShell(JNIEnv*, jobject) {
    auto* ctx = new AndroidShellContext();
    ctx->shell.set_wake_callback([ctx]() { schedule_choreographer_if_needed(ctx); });
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "Created AndroidTapeShell");
    return static_cast<jlong>(reinterpret_cast<intptr_t>(ctx));
}

extern "C" JNIEXPORT void JNICALL
Java_org_kova_ui_KovaSurfaceView_nativeDestroyShell(JNIEnv*, jobject, jlong handle) {
    auto* ctx = from_handle(handle);
    if (!ctx) {
        return;
    }
    ctx->shell.set_wake_callback(nullptr);
    delete ctx;
}

extern "C" JNIEXPORT jobject JNICALL
Java_org_kova_ui_KovaSurfaceView_nativeAcquireTapeBuffer(JNIEnv* env, jobject, jlong handle) {
    auto* ctx = from_handle(handle);
    if (!ctx) {
        return nullptr;
    }
    const auto view = ctx->shell.acquire_pinned_tape_view();
    if (view.empty()) {
        return nullptr;
    }
    return env->NewDirectByteBuffer(const_cast<uint8_t*>(view.data()),
                                    static_cast<jlong>(view.size()));
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_kova_ui_KovaSurfaceView_nativePushInputPacket(JNIEnv* env, jobject, jlong handle,
                                                       jobject packet_buffer) {
    auto* ctx = from_handle(handle);
    if (!ctx || !packet_buffer) {
        return JNI_FALSE;
    }
    const void* raw = env->GetDirectBufferAddress(packet_buffer);
    const jlong cap = env->GetDirectBufferCapacity(packet_buffer);
    if (raw && cap > 0) {
        return ctx->shell.push_input(static_cast<const uint8_t*>(raw), static_cast<size_t>(cap))
            ? JNI_TRUE
            : JNI_FALSE;
    }
    return JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_org_kova_ui_KovaSurfaceView_nativeRequestFrame(JNIEnv*, jobject, jlong handle) {
    auto* ctx = from_handle(handle);
    if (!ctx) {
        return;
    }
    ctx->shell.mark_dirty();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_kova_ui_KovaSurfaceView_nativeConsumeDirty(JNIEnv*, jobject, jlong handle) {
    auto* ctx = from_handle(handle);
    if (!ctx) {
        return JNI_FALSE;
    }
    return ctx->shell.consume_dirty() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_org_kova_ui_KovaSurfaceView_nativeOnLifecycle(JNIEnv*, jobject, jlong handle, jint state) {
    auto* ctx = from_handle(handle);
    if (!ctx) {
        return;
    }
    ctx->shell.set_lifecycle(static_cast<int32_t>(state));
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_kova_ui_KovaSurfaceView_nativeSubmitDemoTape(JNIEnv*, jobject, jlong handle) {
    auto* ctx = from_handle(handle);
    if (!ctx) {
        return JNI_FALSE;
    }
    return ctx->shell.submit_demo_golden_tape() ? JNI_TRUE : JNI_FALSE;
}

#endif // __ANDROID__
