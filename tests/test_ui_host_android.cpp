#include "kova/ui_host/android_host.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <source_location>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// Lightweight JNI & Android NDK stubs for host-side testing of android_jni.cpp
// ---------------------------------------------------------------------------
namespace {

using jboolean = uint8_t;
using jbyte = int8_t;
using jint = int32_t;
using jlong = int64_t;
using jfloat = float;
using jsize = int32_t;

constexpr jboolean JNI_FALSE = 0;
constexpr jboolean JNI_TRUE = 1;
constexpr jint JNI_OK = 0;
constexpr jint JNI_EDETACHED = -2;
constexpr jint JNI_VERSION_1_6 = 0x00010006;

struct MockJObject {
    enum class Kind { Generic, Class, ByteArray, DirectBuffer, Runnable, Surface, HardwareBuffer };
    Kind kind = Kind::Generic;
    std::string name;
    std::vector<uint8_t> bytes;
    void* direct_ptr = nullptr;
    jlong direct_cap = -1;
    std::atomic<int> run_count{0};
    std::atomic<int> global_refs{0};
};

using jobject = MockJObject*;
using jclass = MockJObject*;
using jbyteArray = MockJObject*;
using jfloatArray = MockJObject*;
struct _jmethodID {};
using jmethodID = _jmethodID*;

#define JNIEXPORT
#define JNICALL

struct MockJavaVM;

struct MockJNIEnv {
    MockJavaVM* vm = nullptr;
    std::mutex mutex;
    std::string pending_exception_class;
    std::string pending_exception_msg;
    bool fail_new_byte_array = false;
    bool fail_new_byte_array_with_oom = false;
    bool fail_new_global_ref = false;
    std::atomic<int> active_global_refs{0};
    std::vector<std::unique_ptr<MockJObject>> owned_objects;

    void clear_exception() {
        const std::lock_guard lk(mutex);
        pending_exception_class.clear();
        pending_exception_msg.clear();
    }

    jboolean ExceptionCheck() {
        const std::lock_guard lk(mutex);
        return pending_exception_class.empty() ? JNI_FALSE : JNI_TRUE;
    }

    void ExceptionClear() { clear_exception(); }

    jint GetJavaVM(MockJavaVM** out) {
        if (!vm || !out) return -1;
        *out = vm;
        return JNI_OK;
    }

    jclass FindClass(const char* name) {
        const std::lock_guard lk(mutex);
        auto obj = std::make_unique<MockJObject>();
        obj->kind = MockJObject::Kind::Class;
        obj->name = name ? name : "";
        auto* raw = obj.get();
        owned_objects.push_back(std::move(obj));
        return raw;
    }

    jclass GetObjectClass(jobject) { return FindClass("org/kova/ui/KovaView"); }

    jmethodID GetMethodID(jclass, const char* name, const char*) {
        static _jmethodID run_mid{}, other_mid{};
        return name && std::strcmp(name, "run") == 0 ? &run_mid : &other_mid;
    }

    jmethodID GetStaticMethodID(jclass, const char*, const char*) { static _jmethodID static_mid{}; return &static_mid; }

    jint ThrowNew(jclass cls, const char* msg) {
        const std::lock_guard lk(mutex);
        pending_exception_class = cls ? cls->name : "java/lang/RuntimeException";
        pending_exception_msg = msg ? msg : "";
        return 0;
    }

    jbyteArray NewByteArray(jsize len) {
        const std::lock_guard lk(mutex);
        if (fail_new_byte_array || len < 0) {
            if (fail_new_byte_array_with_oom) {
                pending_exception_class = "java/lang/OutOfMemoryError";
                pending_exception_msg = "mock OOM";
            }
            return nullptr;
        }
        auto obj = std::make_unique<MockJObject>();
        obj->kind = MockJObject::Kind::ByteArray;
        obj->bytes.resize(static_cast<size_t>(len));
        auto* raw = obj.get();
        owned_objects.push_back(std::move(obj));
        return raw;
    }

    void SetByteArrayRegion(jbyteArray arr, jsize start, jsize len, const jbyte* buf) {
        if (!arr || start < 0 || len < 0 || static_cast<size_t>(start + len) > arr->bytes.size()) {
            const std::lock_guard lk(mutex);
            pending_exception_class = "java/lang/ArrayIndexOutOfBoundsException";
            pending_exception_msg = "bounds";
            return;
        }
        if (len > 0) std::memcpy(arr->bytes.data() + start, buf, static_cast<size_t>(len));
    }

    jobject NewDirectByteBuffer(void* addr, jlong cap) {
        const std::lock_guard lk(mutex);
        auto obj = std::make_unique<MockJObject>();
        obj->kind = MockJObject::Kind::DirectBuffer;
        obj->direct_ptr = addr;
        obj->direct_cap = cap;
        auto* raw = obj.get();
        owned_objects.push_back(std::move(obj));
        return raw;
    }

    void* GetDirectBufferAddress(jobject buf) { return buf ? buf->direct_ptr : nullptr; }
    jlong GetDirectBufferCapacity(jobject buf) { return buf ? buf->direct_cap : -1; }

    jobject NewGlobalRef(jobject obj) {
        if (fail_new_global_ref || !obj) return nullptr;
        obj->global_refs.fetch_add(1, std::memory_order_acq_rel);
        active_global_refs.fetch_add(1, std::memory_order_acq_rel);
        return obj;
    }

    void DeleteGlobalRef(jobject obj) {
        if (!obj) return;
        obj->global_refs.fetch_sub(1, std::memory_order_acq_rel);
        active_global_refs.fetch_sub(1, std::memory_order_acq_rel);
    }

    void DeleteLocalRef(jobject) {}

    void CallVoidMethod(jobject obj, jmethodID mid, ...) {
        if (obj && obj->kind == MockJObject::Kind::Runnable && mid != nullptr) {
            obj->run_count.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    jobject CallStaticObjectMethod(jclass, jmethodID, ...) { return nullptr; }
    jboolean CallBooleanMethod(jobject, jmethodID, ...) { return JNI_FALSE; }
    jobject CallObjectMethod(jobject, jmethodID, ...) { return nullptr; }
    jint CallIntMethod(jobject, jmethodID, ...) { return 0; }
    void GetFloatArrayRegion(jfloatArray, jsize, jsize, jfloat*) {}
};

struct MockJavaVM {
    MockJNIEnv* env = nullptr;
    jint GetEnv(void** out, jint) {
        if (!env || !out) return -1;
        *out = env;
        return JNI_OK;
    }
    jint AttachCurrentThread(MockJNIEnv** out, void*) {
        if (!env || !out) return -1;
        *out = env;
        return JNI_OK;
    }
    jint DetachCurrentThread() { return JNI_OK; }
};

using JNIEnv = MockJNIEnv;
using JavaVM = MockJavaVM;

struct ANativeWindow {
    int id = 1;
};
struct ASurfaceControl {
    int id = 1;
};
struct ASurfaceTransactionStats {
    int release_fence_fd = -1;
};
struct AHardwareBuffer {
    uint32_t width = 64;
    uint32_t height = 64;
    uint64_t usage = 0x100u;
};
struct AHardwareBuffer_Desc {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t usage = 0;
};
struct ARect {
    int32_t left, top, right, bottom;
};

constexpr uint64_t AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE = 0x100u;
constexpr int8_t ASURFACE_TRANSACTION_VISIBILITY_SHOW = 1;

using ASurfaceTransaction_OnComplete = void (*)(void*, ASurfaceTransactionStats*);

struct ASurfaceTransaction {
    ASurfaceControl* control = nullptr;
    bool reparented_null = false;
    int acquire_fence_fd = -1;
    void* on_complete_ctx = nullptr;
    ASurfaceTransaction_OnComplete on_complete_fn = nullptr;
};

struct QueuedCompletion {
    void* ctx = nullptr;
    ASurfaceTransaction_OnComplete fn = nullptr;
    bool is_destroy = false;
};

struct MockSurfaceSystem {
    std::mutex mutex;
    std::atomic<int> controls_created{0};
    std::atomic<int> controls_released{0};
    std::atomic<int> destroy_tx_applied{0};
    std::atomic<int> present_tx_applied{0};
    std::atomic<int> open_fds{0};
    std::atomic<int> next_fd{100};
    std::vector<QueuedCompletion> queued;
    AHardwareBuffer default_buffer{};

    void reset() {
        const std::lock_guard lk(mutex);
        controls_created.store(0);
        controls_released.store(0);
        destroy_tx_applied.store(0);
        present_tx_applied.store(0);
        open_fds.store(0);
        next_fd.store(100);
        queued.clear();
    }

    void drain_completions() {
        for (;;) {
            std::vector<QueuedCompletion> batch;
            {
                const std::lock_guard lk(mutex);
                if (queued.empty()) break;
                batch.swap(queued);
            }
            for (const auto& q : batch) {
                ASurfaceTransactionStats stats{-1};
                if (q.fn) q.fn(q.ctx, &stats);
            }
        }
    }
};

MockSurfaceSystem& mock_surface() {
    static MockSurfaceSystem s;
    return s;
}

ANativeWindow* ANativeWindow_fromSurface(JNIEnv*, jobject surface) {
    if (!surface || surface->kind != MockJObject::Kind::Surface) return nullptr;
    return new ANativeWindow{};
}
void ANativeWindow_release(ANativeWindow* win) { delete win; }
ASurfaceControl* ASurfaceControl_createFromWindow(ANativeWindow*, const char*) {
    mock_surface().controls_created.fetch_add(1, std::memory_order_acq_rel);
    return new ASurfaceControl{};
}
void ASurfaceControl_release(ASurfaceControl* ctrl) {
    mock_surface().controls_released.fetch_add(1, std::memory_order_acq_rel);
    delete ctrl;
}
AHardwareBuffer* AHardwareBuffer_fromHardwareBuffer(JNIEnv*, jobject buf) {
    if (!buf || buf->kind != MockJObject::Kind::HardwareBuffer) return nullptr;
    return &mock_surface().default_buffer;
}
void AHardwareBuffer_describe(const AHardwareBuffer* hw, AHardwareBuffer_Desc* out) {
    out->width = hw->width;
    out->height = hw->height;
    out->usage = hw->usage;
}
ASurfaceTransaction* ASurfaceTransaction_create() { return new ASurfaceTransaction{}; }
void ASurfaceTransaction_delete(ASurfaceTransaction* tx) { delete tx; }
void ASurfaceTransaction_setGeometry(ASurfaceTransaction*, ASurfaceControl*, ARect, ARect, int32_t) {}
void ASurfaceTransaction_setBuffer(ASurfaceTransaction* tx, ASurfaceControl* c, AHardwareBuffer*, int acquire_fence_fd) {
    tx->control = c;
    tx->acquire_fence_fd = acquire_fence_fd;
}
void ASurfaceTransaction_setVisibility(ASurfaceTransaction*, ASurfaceControl*, int8_t) {}
void ASurfaceTransaction_reparent(ASurfaceTransaction* tx, ASurfaceControl* c, ASurfaceControl* parent) {
    tx->control = c;
    tx->reparented_null = (parent == nullptr);
}
void ASurfaceTransaction_setOnComplete(ASurfaceTransaction* tx, void* ctx, ASurfaceTransaction_OnComplete fn) {
    tx->on_complete_ctx = ctx;
    tx->on_complete_fn = fn;
}
void ASurfaceTransaction_apply(ASurfaceTransaction* tx) {
    if (tx->acquire_fence_fd >= 0) {
        mock_surface().open_fds.fetch_sub(1, std::memory_order_acq_rel);
        tx->acquire_fence_fd = -1;
    }
    if (tx->reparented_null) {
        mock_surface().destroy_tx_applied.fetch_add(1, std::memory_order_acq_rel);
    } else {
        mock_surface().present_tx_applied.fetch_add(1, std::memory_order_acq_rel);
    }
    if (tx->on_complete_fn) {
        const std::lock_guard lk(mock_surface().mutex);
        mock_surface().queued.push_back({tx->on_complete_ctx, tx->on_complete_fn, tx->reparented_null});
    }
}
int ASurfaceTransactionStats_getPreviousReleaseFenceFd(ASurfaceTransactionStats* stats, ASurfaceControl*) {
    return stats ? stats->release_fence_fd : -1;
}

} // namespace

namespace kova::ui_host {
struct pollfd {
    int fd;
    short events;
    short revents;
};
constexpr short POLLIN = 1;
inline int fence_dup(int fd) noexcept {
    if (fd < 0) return -1;
    mock_surface().open_fds.fetch_add(1, std::memory_order_acq_rel);
    return mock_surface().next_fd.fetch_add(1, std::memory_order_acq_rel);
}
inline int fence_close(int fd) noexcept {
    if (fd >= 0) mock_surface().open_fds.fetch_sub(1, std::memory_order_acq_rel);
    return 0;
}
inline int fence_poll(pollfd*, unsigned long, int) noexcept { return 1; }

inline std::function<void()> g_test_after_present_lookup;
inline std::function<void()> g_test_ax_tree_hook;
inline std::function<void()> g_test_virtual_ax_hook;
} // namespace kova::ui_host

#define KOVA_ANDROID_JNI_TEST_STUBS 1
#define KOVA_ANDROID_API29_AVAILABLE() (true)
#include "../src/ui_host/android/android_jni.cpp"

using namespace kova::ui;
using namespace kova::ui_host;

namespace {

void check(bool condition, std::source_location at = std::source_location::current()) {
    if (!condition) throw std::runtime_error("Android host check failed at line " + std::to_string(at.line()));
}

class Reader {
public:
    explicit Reader(std::span<const std::byte> bytes) : bytes_(bytes) {}

    template<class T>
    T take() {
        check(bytes_.size() >= sizeof(T));
        T value;
        std::memcpy(&value, bytes_.data(), sizeof(T));
        bytes_ = bytes_.subspan(sizeof(T));
        return value;
    }

    void command(AndroidMountOpcode code, NodeId id) {
        check(take<AndroidMountOpcode>() == code);
        check(take<NodeId>() == id);
    }

    std::string_view string() {
        const auto size = take<uint32_t>();
        check(size <= bytes_.size());
        const std::string_view result(reinterpret_cast<const char*>(bytes_.data()), size);
        bytes_ = bytes_.subspan(size);
        return result;
    }

    bool empty() const { return bytes_.empty(); }

private:
    std::span<const std::byte> bytes_;
};

void mount_frames() {
    std::vector<std::vector<std::byte>> frames;
    bool marked = false;
    AndroidNativeHost host({
        .submit = [&](auto bytes) { frames.emplace_back(bytes.begin(), bytes.end()); },
        .measure = [](auto text, uint32_t font, float size, float width) {
            check(text == "10.5" && font == (kAndroidTabularNums | 2) && size == 14 && width == 80);
            return ShapedText{37, 14, 1};
        },
        .has_marked_text = [&] { return marked; },
    });
    check(host.measure_text("10.5", kAndroidTabularNums | 2, 14, 80) == ShapedText{37, 14, 1});

    const NodeId root = 1;
    const NodeId id = 2;
    const NodeId sibling = 3;
    const std::string input_text("a\0😀", 6);

    FrameArena arena;
    auto push_create = [&](NodeId nid, NodeId parent, PrimitiveKind prim, Role role, std::string_view name, uint8_t flags = 0) {
        KovaMountOp op{};
        op.opcode = KOVA_MOUNT_CREATE_NODE;
        op.node_id = nid;
        op.payload.create = {{parent, 0}, nid, static_cast<uint8_t>(prim), static_cast<uint8_t>(role),
                             flags, 0, arena.copy_string(name), {}};
        arena.push(op);
    };
    auto push_bounds = [&](NodeId nid, Rect r) {
        KovaMountOp op{};
        op.opcode = KOVA_MOUNT_SET_BOUNDS;
        op.node_id = nid;
        op.payload.bounds = {r, 0.0f, 0u};
        arena.push(op);
    };

    push_create(root, kNoNode, PrimitiveKind::Scroll, Role::Group, "Root");
    push_bounds(root, {0, 0, 180, 150});

    push_create(id, root, PrimitiveKind::Input, Role::TextBox, "Édit", BOUNDARY_REPAINT_LAYER);
    push_bounds(id, {0, 0, 160, 32});
    {
        KovaMountOp top{};
        top.opcode = KOVA_MOUNT_SET_TEXT;
        top.node_id = id;
        top.payload.text = {arena.copy_string(input_text), kAndroidTabularNums, 14.0f, 0, 0, 0, 0};
        arena.push(top);

        KovaMountOp pop{};
        pop.opcode = KOVA_MOUNT_SET_PAINT;
        pop.node_id = id;
        pop.payload.paint.bg = 0x102030ff;
        arena.push(pop);

        KovaMountOp cop{};
        cop.opcode = KOVA_MOUNT_SET_COMPOSITE;
        cop.node_id = id;
        Composite comp{};
        comp.tx = 10.0f;
        cop.payload.composite = comp;
        arena.push(cop);

        KovaMountOp lop{};
        lop.opcode = KOVA_MOUNT_SET_REPAINT_LAYER;
        lop.node_id = id;
        lop.payload.repaint_layer = 1;
        arena.push(lop);
    }

    push_create(sibling, root, PrimitiveKind::Overlay, Role::Dialog, "Sheet");
    push_bounds(sibling, {10, 10, 80, 40});

    const auto batch = arena.seal();
    const std::array<AndroidMountUpdate, 3> extensions{
        AndroidScroll{root, 1.4f, 29.7f, true},
        AndroidDialogUpdate{sibling, AndroidDialog::BottomSheet, "Sheet"},
        AndroidGpuSurface{root, true},
    };
    host.set_human_editing(true);
    host.apply(batch, extensions);
    check(frames.size() == 1);
    Reader reader(frames.back());
    check(reader.take<uint32_t>() == kAndroidMountMagic);
    check(reader.take<uint32_t>() == frames.back().size());
    check(reader.take<uint32_t>() == batch.size() + extensions.size());
    check(reader.take<uint32_t>() == 1 && host.is_human_editing());
    for (uint32_t i = 0; i < batch.size(); ++i) {
        const auto op = batch.op(i);
        reader.command(static_cast<AndroidMountOpcode>(op.opcode), op.node_id);
        switch (static_cast<MountOpcode>(op.opcode)) {
        case MountOpcode::CreateNode:
            check(reader.take<NodeId>() == op.payload.create.placement.parent);
            check(reader.take<NodeId>() == op.payload.create.placement.before);
            check(reader.take<uint8_t>() == op.payload.create.primitive);
            check(reader.take<uint8_t>() == op.payload.create.role);
            check(reader.take<uint8_t>() == op.payload.create.boundary_flags);
            check(reader.string() == batch.string(op.payload.create.name));
            break;
        case MountOpcode::SetBounds:
            check(reader.take<KovaMountBounds>().rect == op.payload.bounds.rect);
            break;
        case MountOpcode::SetText:
            check(reader.take<uint32_t>() == kAndroidTabularNums);
            check(reader.take<float>() == 14 && reader.string() == input_text);
            break;
        case MountOpcode::SetPaint:
            check(reader.take<Paint>() == op.payload.paint);
            break;
        case MountOpcode::SetComposite:
            check(reader.take<Composite>() == op.payload.composite);
            break;
        case MountOpcode::SetRepaintLayer:
            check(reader.take<uint8_t>() == op.payload.repaint_layer);
            break;
        default:
            throw std::runtime_error("unexpected initial mount operation");
        }
    }
    reader.command(AndroidMountOpcode::Scroll, root);
    check(reader.take<float>() == 1.4f && reader.take<float>() == 29.7f && reader.take<uint8_t>() == 1);
    reader.command(AndroidMountOpcode::Dialog, sibling);
    check(reader.take<AndroidDialog>() == AndroidDialog::BottomSheet && reader.string() == "Sheet");
    reader.command(AndroidMountOpcode::GpuSurface, root);
    check(reader.take<uint8_t>() == 1 && reader.empty());

    FrameArena changes;
    KovaMountOp move{};
    move.opcode = KOVA_MOUNT_MOVE_NODE;
    move.node_id = id;
    move.payload.move = KovaMountPlacement{root, sibling};
    changes.push(move);
    KovaMountOp rem{};
    rem.opcode = KOVA_MOUNT_REMOVE_NODE;
    rem.node_id = sibling;
    changes.push(rem);
    host.apply(changes.seal());
    reader = Reader(std::span(frames.back()).subspan(16));
    reader.command(AndroidMountOpcode::Move, id);
    check(reader.take<NodeId>() == root && reader.take<NodeId>() == sibling);
    reader.command(AndroidMountOpcode::Remove, sibling);
    check(reader.empty());

    host.set_human_editing(false);
    marked = true;
    check(host.has_marked_text() && host.is_human_editing());
    marked = false;
    host.flush_deferred_text();
    reader = Reader(std::span(frames.back()).subspan(8));
    check(reader.take<uint32_t>() == 0 && reader.take<uint32_t>() == 0 && reader.empty());

    FrameArena bad_arena;
    KovaMountOp bad_op{};
    bad_op.opcode = 255;
    bad_op.node_id = id;
    bad_arena.push(bad_op);
    try {
        host.apply(bad_arena.seal());
        check(false);
    } catch (const std::invalid_argument&) {
        check(frames.size() == 3);
    }
}

void scene_agent_and_hit_test() {
    AndroidNativeHost host({
        .submit = [](auto) {},
        .measure = [](auto, auto, auto, auto) { return ShapedText{60, 14, 1}; },
    });
    FrameArena arena;
    KovaMountOp c_root{};
    c_root.opcode = KOVA_MOUNT_CREATE_NODE;
    c_root.node_id = 1;
    c_root.payload.create = {{kNoNode, 0}, 1, static_cast<uint8_t>(PrimitiveKind::View), static_cast<uint8_t>(Role::Group),
                             0, 0, arena.copy_string("Settings"), {}};
    arena.push(c_root);
    KovaMountOp b_root{};
    b_root.opcode = KOVA_MOUNT_SET_BOUNDS;
    b_root.node_id = 1;
    b_root.payload.bounds = {{0, 0, 200, 120}, 0, 0};
    arena.push(b_root);

    KovaMountOp c_in{};
    c_in.opcode = KOVA_MOUNT_CREATE_NODE;
    c_in.node_id = 2;
    c_in.payload.create = {{1, 0}, 2, static_cast<uint8_t>(PrimitiveKind::Input), static_cast<uint8_t>(Role::TextBox),
                           0, 0, arena.copy_string("Project name"), {}};
    arena.push(c_in);
    KovaMountOp b_in{};
    b_in.opcode = KOVA_MOUNT_SET_BOUNDS;
    b_in.node_id = 2;
    b_in.payload.bounds = {{12, 16, 120, 28}, 0, 0};
    arena.push(b_in);
    KovaMountOp t_in{};
    t_in.opcode = KOVA_MOUNT_SET_TEXT;
    t_in.node_id = 2;
    t_in.payload.text = {arena.copy_string("fn main()"), 0, 14.0f, 0, 0, 0, 0};
    arena.push(t_in);
    const TextSpanRun spans[2] = {{0, 2, 0xc084fcff, 0, 1}, {3, 4, 0x60a5faff, 0, 0}};
    KovaMountOp s_in{};
    s_in.opcode = KOVA_MOUNT_SET_TEXT_SPANS;
    s_in.node_id = 2;
    s_in.payload.text_spans = arena.copy_text_spans(spans);
    arena.push(s_in);

    host.apply(arena.seal());
    check(host.text_spans_of(2).size() == 2);
    check(host.hit_test({200, 120}, 40, 24) == 2u);

    const auto snap = host.agent_snapshot();
    check(snap.find("fn main()") != std::string::npos);

    host.set_human_editing(true);
    check(host.agent_act(R"({"ref":"n2","action":"set_value","args":"blocked"})").find("human_editing") != std::string::npos);
    host.set_human_editing(false);
    check(host.agent_act(R"({"ref":"n2","action":"set_value","args":"Updated"})").find("\"ok\":true") != std::string::npos);
    check(host.agent_query(R"({"text":"Project"})").find("Updated") != std::string::npos);
}

void gpu_handle_lifecycle_and_double_destroy() {
    mock_surface().reset();
    MockJavaVM vm{};
    MockJNIEnv env{};
    vm.env = &env;
    env.vm = &vm;

    MockJObject surface{MockJObject::Kind::Surface};
    MockJObject buffer{MockJObject::Kind::HardwareBuffer};
    MockJObject r1{MockJObject::Kind::Runnable};
    MockJObject r2{MockJObject::Kind::Runnable};

    // Invalid handles are rejected safely.
    check(Java_org_kova_ui_KovaGpuView_nativePresent(&env, nullptr, 0, &buffer, -1, 64, 64, &r1) == JNI_FALSE);
    check(Java_org_kova_ui_KovaGpuView_nativePresent(&env, nullptr, -7, &buffer, -1, 64, 64, &r1) == JNI_FALSE);
    check(Java_org_kova_ui_KovaGpuView_nativePresent(&env, nullptr, 99999, &buffer, -1, 64, 64, &r1) == JNI_FALSE);
    Java_org_kova_ui_KovaGpuView_nativeDestroyControl(&env, nullptr, 0);
    Java_org_kova_ui_KovaGpuView_nativeDestroyControl(&env, nullptr, 99999);

    const jlong h = Java_org_kova_ui_KovaGpuView_nativeCreateControl(&env, nullptr, &surface);
    check(h > 0);
    check(mock_surface().controls_created.load() == 1);

    // Two presents with release callbacks and fence fds.
    check(Java_org_kova_ui_KovaGpuView_nativePresent(&env, nullptr, h, &buffer, 5, 64, 64, &r1) == JNI_TRUE);
    check(Java_org_kova_ui_KovaGpuView_nativePresent(&env, nullptr, h, &buffer, 6, 64, 64, &r2) == JNI_TRUE);
    check(env.active_global_refs.load() == 2);

    // Destroy revokes handle mapping once; second destroy is a no-op.
    Java_org_kova_ui_KovaGpuView_nativeDestroyControl(&env, nullptr, h);
    Java_org_kova_ui_KovaGpuView_nativeDestroyControl(&env, nullptr, h);
    check(mock_surface().destroy_tx_applied.load() == 1);

    // Present after destroy safely returns JNI_FALSE without leaking refs or fds.
    MockJObject r3{MockJObject::Kind::Runnable};
    check(Java_org_kova_ui_KovaGpuView_nativePresent(&env, nullptr, h, &buffer, 7, 64, 64, &r3) == JNI_FALSE);
    check(r3.run_count.load() == 0);
    check(mock_surface().open_fds.load() == 0);

    // Control must stay alive until all in-flight completion callbacks finish.
    check(mock_surface().controls_released.load() == 0);
    mock_surface().drain_completions();

    check(mock_surface().controls_released.load() == 1);
    check(r1.run_count.load() == 1);
    check(r2.run_count.load() == 1);
    check(env.active_global_refs.load() == 0);
    check(mock_surface().open_fds.load() == 0);
    check(env.ExceptionCheck() == JNI_FALSE);
}

void gpu_present_destroy_race_window() {
    mock_surface().reset();
    MockJavaVM vm{};
    MockJNIEnv env{};
    vm.env = &env;
    env.vm = &vm;

    MockJObject surface{MockJObject::Kind::Surface};
    MockJObject buffer{MockJObject::Kind::HardwareBuffer};
    MockJObject r_inflight{MockJObject::Kind::Runnable};

    const jlong h = Java_org_kova_ui_KovaGpuView_nativeCreateControl(&env, nullptr, &surface);
    check(h > 0);

    std::mutex mu;
    std::condition_variable cv;
    bool present_entered = false;
    bool destroy_finished = false;

    g_test_after_present_lookup = [&] {
        std::unique_lock lk(mu);
        present_entered = true;
        cv.notify_all();
        cv.wait(lk, [&] { return destroy_finished; });
    };

    jboolean present_result = JNI_TRUE;
    std::thread presenter([&] {
        present_result = Java_org_kova_ui_KovaGpuView_nativePresent(&env, nullptr, h, &buffer, 9, 64, 64, &r_inflight);
    });

    {
        std::unique_lock lk(mu);
        cv.wait(lk, [&] { return present_entered; });
    }

    // Revoke handle while presenter already holds a shared_ptr<GpuControl>.
    Java_org_kova_ui_KovaGpuView_nativeDestroyControl(&env, nullptr, h);
    mock_surface().drain_completions();
    // Control must still be alive because presenter holds st!
    check(mock_surface().controls_released.load() == 0);

    {
        std::lock_guard lk(mu);
        destroy_finished = true;
    }
    cv.notify_all();
    presenter.join();
    g_test_after_present_lookup = nullptr;

    check(present_result == JNI_FALSE);
    check(r_inflight.run_count.load() == 0);
    check(mock_surface().controls_released.load() == 1);
    check(env.active_global_refs.load() == 0);
    check(mock_surface().open_fds.load() == 0);
}

void gpu_concurrent_present_and_destroy_stress() {
    mock_surface().reset();
    MockJavaVM vm{};
    MockJNIEnv env{};
    vm.env = &env;
    env.vm = &vm;

    MockJObject surface{MockJObject::Kind::Surface};
    MockJObject buffer{MockJObject::Kind::HardwareBuffer};

    constexpr int kRounds = 40;
    constexpr int kPresenterThreads = 4;
    constexpr int kPresentsPerThread = 8;

    for (int round = 0; round < kRounds; ++round) {
        const jlong h = Java_org_kova_ui_KovaGpuView_nativeCreateControl(&env, nullptr, &surface);
        check(h > 0);

        std::array<MockJObject, kPresenterThreads * kPresentsPerThread> runnables{};
        std::array<std::atomic<bool>, kPresenterThreads * kPresentsPerThread> succeeded{};
        for (auto& r : runnables) r.kind = MockJObject::Kind::Runnable;
        for (auto& s : succeeded) s.store(false);

        std::atomic<bool> start{false};
        std::vector<std::thread> threads;
        for (int t = 0; t < kPresenterThreads; ++t) {
            threads.emplace_back([&, t] {
                while (!start.load(std::memory_order_acquire)) {}
                for (int i = 0; i < kPresentsPerThread; ++i) {
                    const int idx = t * kPresentsPerThread + i;
                    const jboolean ok = Java_org_kova_ui_KovaGpuView_nativePresent(
                        &env, nullptr, h, &buffer, (idx % 2 == 0) ? 11 : -1, 64, 64, &runnables[idx]);
                    succeeded[idx].store(ok == JNI_TRUE, std::memory_order_release);
                }
            });
        }
        for (int d = 0; d < 2; ++d) {
            threads.emplace_back([&] {
                while (!start.load(std::memory_order_acquire)) {}
                Java_org_kova_ui_KovaGpuView_nativeDestroyControl(&env, nullptr, h);
            });
        }

        start.store(true, std::memory_order_release);
        for (auto& th : threads) th.join();

        mock_surface().drain_completions();

        for (int idx = 0; idx < kPresenterThreads * kPresentsPerThread; ++idx) {
            const int expected = succeeded[idx].load(std::memory_order_acquire) ? 1 : 0;
            check(runnables[idx].run_count.load(std::memory_order_acquire) == expected);
        }
        // New present after destroy must fail.
        MockJObject late{MockJObject::Kind::Runnable};
        check(Java_org_kova_ui_KovaGpuView_nativePresent(&env, nullptr, h, &buffer, -1, 64, 64, &late) == JNI_FALSE);
        check(late.run_count.load() == 0);
    }

    check(mock_surface().controls_created.load() == kRounds);
    check(mock_surface().controls_released.load() == kRounds);
    check(mock_surface().destroy_tx_applied.load() == kRounds);
    check(env.active_global_refs.load() == 0);
    check(mock_surface().open_fds.load() == 0);
    check(env.ExceptionCheck() == JNI_FALSE);
}

void jni_accessibility_utf8_and_exception_translation() {
    MockJavaVM vm{};
    MockJNIEnv env{};
    vm.env = &env;
    env.vm = &vm;

    AndroidNativeHost host({
        .submit = [](auto) {},
        .measure = [](auto, auto, auto, auto) { return ShapedText{40, 14, 1}; },
    });
    FrameArena arena;
    KovaMountOp c_root{};
    c_root.opcode = KOVA_MOUNT_CREATE_NODE;
    c_root.node_id = 1;
    c_root.payload.create = {{kNoNode, 0}, 1, static_cast<uint8_t>(PrimitiveKind::Canvas), static_cast<uint8_t>(Role::Group),
                             0, 0, arena.copy_string("CanvasRoot"), {}};
    arena.push(c_root);
    KovaMountOp b_root{};
    b_root.opcode = KOVA_MOUNT_SET_BOUNDS;
    b_root.node_id = 1;
    b_root.payload.bounds = {{0, 0, 200, 120}, 0, 0};
    arena.push(b_root);
    host.apply(arena.seal());

    const jlong host_ptr = reinterpret_cast<jlong>(&host);

    // 1. Null host_ptr returns nullptr without exception.
    check(Java_org_kova_ui_KovaView_nativeAccessibilityTreeJson(&env, nullptr, 0) == nullptr);
    check(env.ExceptionCheck() == JNI_FALSE);
    check(Java_org_kova_ui_KovaView_nativeVirtualAxSubtree(&env, nullptr, 0, 1) == nullptr);
    check(env.ExceptionCheck() == JNI_FALSE);

    // 2. Valid UTF-8 accessibility JSON and virtual AX subtree succeed.
    const char* valid_key = "row-1";
    const char* valid_label = "Édit 😀";
    const char* valid_val = "ok";
    const KovaVirtualAxItemC valid_item{
        10, static_cast<uint8_t>(Role::Button), 0, 0, {4, 8, 80, 24},
        valid_key, static_cast<uint32_t>(std::strlen(valid_key)), 0,
        valid_label, static_cast<uint32_t>(std::strlen(valid_label)), 0,
        valid_val, static_cast<uint32_t>(std::strlen(valid_val)), 0,
    };
    check(host.set_virtual_ax_subtree(1, std::span(&valid_item, 1)));

    const jbyteArray ax_json = Java_org_kova_ui_KovaView_nativeAccessibilityTreeJson(&env, nullptr, host_ptr);
    check(ax_json != nullptr && !ax_json->bytes.empty() && env.ExceptionCheck() == JNI_FALSE);
    const jbyteArray vax = Java_org_kova_ui_KovaView_nativeVirtualAxSubtree(&env, nullptr, host_ptr, 1);
    check(vax != nullptr && env.ExceptionCheck() == JNI_FALSE);
    const std::string vax_str(reinterpret_cast<const char*>(vax->bytes.data()), vax->bytes.size());
    check(vax_str.find("row-1\t") != std::string::npos);
    check(vax_str.find("Édit 😀") != std::string::npos);

    // 3. Invalid UTF-8 in virtual AX subtree is rejected with IllegalArgumentException.
    const std::array<std::string, 4> bad_utf8_cases = {
        std::string("\xFF\xFE", 2),
        std::string("\x80", 1),
        std::string("\xC0\xAF", 2),
        std::string("\xED\xA0\x80", 3),
    };
    for (const auto& bad : bad_utf8_cases) {
        const KovaVirtualAxItemC bad_item{
            11, static_cast<uint8_t>(Role::Button), 0, 0, {0, 0, 10, 10},
            valid_key, static_cast<uint32_t>(std::strlen(valid_key)), 0,
            bad.data(), static_cast<uint32_t>(bad.size()), 0,
            valid_val, static_cast<uint32_t>(std::strlen(valid_val)), 0,
        };
        check(host.set_virtual_ax_subtree(1, std::span(&bad_item, 1)));
        env.clear_exception();
        check(Java_org_kova_ui_KovaView_nativeVirtualAxSubtree(&env, nullptr, host_ptr, 1) == nullptr);
        check(env.ExceptionCheck() == JNI_TRUE);
        check(env.pending_exception_class == "java/lang/IllegalArgumentException");
    }
    // Restore valid virtual AX item.
    check(host.set_virtual_ax_subtree(1, std::span(&valid_item, 1)));
    env.clear_exception();

    // 4. JNI allocation failure (NewByteArray returns nullptr, with and without pending OOM).
    for (const bool with_oom : {false, true}) {
        env.fail_new_byte_array = true;
        env.fail_new_byte_array_with_oom = with_oom;

        env.clear_exception();
        check(Java_org_kova_ui_KovaView_nativeAccessibilityTreeJson(&env, nullptr, host_ptr) == nullptr);
        check(env.ExceptionCheck() == JNI_TRUE);
        check(env.pending_exception_class == "java/lang/OutOfMemoryError");

        env.clear_exception();
        check(Java_org_kova_ui_KovaView_nativeVirtualAxSubtree(&env, nullptr, host_ptr, 1) == nullptr);
        check(env.ExceptionCheck() == JNI_TRUE);
        check(env.pending_exception_class == "java/lang/OutOfMemoryError");
    }
    env.fail_new_byte_array = false;
    env.fail_new_byte_array_with_oom = false;
    env.clear_exception();

    // NewGlobalRef allocation failure in nativePresent returns JNI_FALSE without leaking fd.
    mock_surface().reset();
    MockJObject surface{MockJObject::Kind::Surface};
    MockJObject buffer{MockJObject::Kind::HardwareBuffer};
    MockJObject cb{MockJObject::Kind::Runnable};
    const jlong gh = Java_org_kova_ui_KovaGpuView_nativeCreateControl(&env, nullptr, &surface);
    check(gh > 0);
    env.fail_new_global_ref = true;
    check(Java_org_kova_ui_KovaGpuView_nativePresent(&env, nullptr, gh, &buffer, 13, 64, 64, &cb) == JNI_FALSE);
    check(mock_surface().open_fds.load() == 0);
    env.fail_new_global_ref = false;
    Java_org_kova_ui_KovaGpuView_nativeDestroyControl(&env, nullptr, gh);
    mock_surface().drain_completions();

    // 5. Host methods throwing std::invalid_argument, std::bad_alloc, std::runtime_error, and non-std exceptions.
    struct HookGuard {
        ~HookGuard() {
            g_test_ax_tree_hook = nullptr;
            g_test_virtual_ax_hook = nullptr;
        }
    } hook_guard;

    const auto check_hook_exception = [&](std::function<void()> thrower, const std::string& expected_cls) {
        g_test_ax_tree_hook = thrower;
        env.clear_exception();
        check(Java_org_kova_ui_KovaView_nativeAccessibilityTreeJson(&env, nullptr, host_ptr) == nullptr);
        check(env.ExceptionCheck() == JNI_TRUE);
        check(env.pending_exception_class == expected_cls);
        g_test_ax_tree_hook = nullptr;

        g_test_virtual_ax_hook = thrower;
        env.clear_exception();
        check(Java_org_kova_ui_KovaView_nativeVirtualAxSubtree(&env, nullptr, host_ptr, 1) == nullptr);
        check(env.ExceptionCheck() == JNI_TRUE);
        check(env.pending_exception_class == expected_cls);
        g_test_virtual_ax_hook = nullptr;
    };

    check_hook_exception([] { throw std::invalid_argument("bad arg"); }, "java/lang/IllegalArgumentException");
    check_hook_exception([] { throw std::bad_alloc(); }, "java/lang/OutOfMemoryError");
    check_hook_exception([] { throw std::runtime_error("host failed"); }, "java/lang/RuntimeException");
    check_hook_exception([] { throw 42; }, "java/lang/RuntimeException");

    // 6. nativeMountBatch invalid buffer translates to IllegalArgumentException without escaping.
    env.clear_exception();
    MockJObject view{MockJObject::Kind::Generic};
    Java_org_kova_ui_KovaView_nativeMountBatch(&env, &view, nullptr);
    check(env.ExceptionCheck() == JNI_TRUE);
    check(env.pending_exception_class == "java/lang/IllegalArgumentException");
    env.clear_exception();
}

} // namespace

int main() {
    mount_frames();
    scene_agent_and_hit_test();
    gpu_handle_lifecycle_and_double_destroy();
    gpu_present_destroy_race_window();
    gpu_concurrent_present_and_destroy_stress();
    jni_accessibility_utf8_and_exception_translation();
    std::cout << "PASS test_ui_host_android\n";
    return 0;
}
