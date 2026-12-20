#ifndef KOVA_ANDROID_JNI_TEST_STUBS
#include "kova/ui_host/android_jni.hpp"
#include <android/hardware_buffer_jni.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <poll.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef KOVA_ANDROID_API29_AVAILABLE
#define KOVA_ANDROID_API29_AVAILABLE() (__builtin_available(android 29, *))
#endif

namespace kova::ui_host {
#ifndef KOVA_ANDROID_JNI_TEST_STUBS
inline int fence_dup(int fd) noexcept { return ::dup(fd); }
inline int fence_close(int fd) noexcept { return ::close(fd); }
inline int fence_poll(pollfd* fds, nfds_t nfds, int timeout) noexcept { return ::poll(fds, nfds, timeout); }
#endif
namespace {

class Env {
public:
    explicit Env(JavaVM* vm) : vm_(vm) {
        if (!vm_) throw std::runtime_error("missing Android JVM");
        const auto rc = vm_->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6);
        if (rc == JNI_EDETACHED) {
            if (vm_->AttachCurrentThread(&env_, nullptr) != JNI_OK) {
                throw std::runtime_error("cannot attach Android engine thread");
            }
            attached_ = true;
        } else if (rc != JNI_OK) {
            throw std::runtime_error("cannot get Android JNI environment");
        }
    }
    ~Env() {
        if (attached_) vm_->DetachCurrentThread();
    }
    JNIEnv* operator->() const { return env_; }
    operator JNIEnv*() const { return env_; }

private:
    JavaVM* vm_;
    JNIEnv* env_ = nullptr;
    bool attached_ = false;
};

template <class T>
class LocalRef {
public:
    LocalRef(JNIEnv* env, T v) : env_(env), v_(v) {}
    ~LocalRef() {
        if (v_ && env_) env_->DeleteLocalRef(v_);
    }
    LocalRef(const LocalRef&) = delete;
    LocalRef& operator=(const LocalRef&) = delete;
    operator T() const { return v_; }
    T release() noexcept { return std::exchange(v_, nullptr); }

private:
    JNIEnv* env_;
    T v_;
};

void checked(JNIEnv* env) {
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        throw std::runtime_error("Android View rejected a JNI request");
    }
}

template <class T>
T required(JNIEnv* env, T obj) {
    checked(env);
    if (!obj) throw std::runtime_error("cannot resolve Android JNI binding");
    return obj;
}

bool is_valid_utf8(std::string_view text) noexcept {
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = bytes[i];
        if (c <= 0x7Fu) {
            ++i;
        } else if (c >= 0xC2u && c <= 0xDFu) {
            if (i + 1 >= n || (bytes[i + 1] & 0xC0u) != 0x80u) return false;
            i += 2;
        } else if (c == 0xE0u) {
            if (i + 2 >= n || bytes[i + 1] < 0xA0u || bytes[i + 1] > 0xBFu ||
                (bytes[i + 2] & 0xC0u) != 0x80u) return false;
            i += 3;
        } else if ((c >= 0xE1u && c <= 0xECu) || (c >= 0xEEu && c <= 0xEFu)) {
            if (i + 2 >= n || (bytes[i + 1] & 0xC0u) != 0x80u ||
                (bytes[i + 2] & 0xC0u) != 0x80u) return false;
            i += 3;
        } else if (c == 0xEDu) {
            if (i + 2 >= n || bytes[i + 1] < 0x80u || bytes[i + 1] > 0x9Fu ||
                (bytes[i + 2] & 0xC0u) != 0x80u) return false;
            i += 3;
        } else if (c == 0xF0u) {
            if (i + 3 >= n || bytes[i + 1] < 0x90u || bytes[i + 1] > 0xBFu ||
                (bytes[i + 2] & 0xC0u) != 0x80u || (bytes[i + 3] & 0xC0u) != 0x80u) return false;
            i += 4;
        } else if (c >= 0xF1u && c <= 0xF3u) {
            if (i + 3 >= n || (bytes[i + 1] & 0xC0u) != 0x80u ||
                (bytes[i + 2] & 0xC0u) != 0x80u || (bytes[i + 3] & 0xC0u) != 0x80u) return false;
            i += 4;
        } else if (c == 0xF4u) {
            if (i + 3 >= n || bytes[i + 1] < 0x80u || bytes[i + 1] > 0x8Fu ||
                (bytes[i + 2] & 0xC0u) != 0x80u || (bytes[i + 3] & 0xC0u) != 0x80u) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

void throw_java_exception(JNIEnv* env, const char* cls_name, const char* msg) noexcept {
    if (!env) return;
    try {
        if (env->ExceptionCheck()) return;
        const char* safe_msg = msg ? msg : "Android JNI error";
        if (const LocalRef cls(env, env->FindClass(cls_name)); cls) {
            if (!env->ExceptionCheck()) {
                env->ThrowNew(cls, safe_msg);
            }
        } else {
            if (env->ExceptionCheck()) env->ExceptionClear();
            if (const LocalRef fallback(env, env->FindClass("java/lang/RuntimeException"));
                fallback && !env->ExceptionCheck()) {
                env->ThrowNew(fallback, safe_msg);
            } else if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
        }
    } catch (...) {
        // Never allow any C++ exception to cross the JNI boundary.
    }
}

void translate_jni_exception(JNIEnv* env, const char* default_cls = "java/lang/RuntimeException") noexcept {
    try {
        throw;
    } catch (const std::invalid_argument& err) {
        throw_java_exception(env, "java/lang/IllegalArgumentException", err.what());
    } catch (const std::length_error& err) {
        throw_java_exception(env, "java/lang/IllegalArgumentException", err.what());
    } catch (const std::bad_alloc&) {
        throw_java_exception(env, "java/lang/OutOfMemoryError", "Android JNI allocation failed");
    } catch (const std::exception& err) {
        throw_java_exception(env, default_cls, err.what());
    } catch (...) {
        throw_java_exception(env, default_cls, "unknown Android JNI error");
    }
}

jbyteArray utf8(JNIEnv* env, std::string_view text) {
    if (!env) throw std::invalid_argument("missing Android JNI environment");
    if (!is_valid_utf8(text)) throw std::invalid_argument("invalid UTF-8 in Android JNI string");
    if (text.size() > size_t(std::numeric_limits<jsize>::max())) {
        throw std::length_error("Android JNI string too large");
    }
    const auto len = static_cast<jsize>(text.size());
    LocalRef bytes(env, env->NewByteArray(len));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        throw std::bad_alloc();
    }
    if (!bytes) throw std::bad_alloc();
    if (len) {
        env->SetByteArrayRegion(bytes, 0, len, reinterpret_cast<const jbyte*>(text.data()));
        checked(env);
    }
    return bytes.release();
}

jmethodID method(JNIEnv* env, jclass cls, const char* n, const char* s) {
    return required(env, env->GetMethodID(cls, n, s));
}

void submit(JNIEnv* env, jobject view, jmethodID mid, std::span<const std::byte> bytes) {
    const LocalRef buf(env, required(env, env->NewDirectByteBuffer(const_cast<std::byte*>(bytes.data()), bytes.size())));
    env->CallVoidMethod(view, mid, static_cast<jobject>(buf));
    checked(env);
}

struct Binding {
    JavaVM* vm = nullptr;
    jobject view = nullptr;
    jclass measurer = nullptr;
    jmethodID submit = nullptr, measure = nullptr, editing = nullptr, marked = nullptr, confirm = nullptr;
    jmethodID await = nullptr, cancel = nullptr, run_on_ui = nullptr;
    ~Binding() {
        if (!vm) return;
        try {
            Env e(vm);
            if (view) e->DeleteGlobalRef(view);
            if (measurer) e->DeleteGlobalRef(measurer);
        } catch (...) {}
    }
};

struct UiCallback {
    const std::function<void()>* dispatch = nullptr;
    std::exception_ptr failure;
};

struct GpuBufferRelease {
    JavaVM* vm = nullptr;
    std::atomic<jobject> callback{nullptr};

    bool has_callback() const noexcept {
        return callback.load(std::memory_order_acquire) != nullptr;
    }

    void release_ref(JNIEnv* env = nullptr) noexcept {
        const auto cb = callback.exchange(nullptr, std::memory_order_acq_rel);
        if (!cb) return;
        if (env) {
            env->DeleteGlobalRef(cb);
            return;
        }
        if (!vm) return;
        try {
            Env e(vm);
            e->DeleteGlobalRef(cb);
        } catch (...) {}
    }

    void complete() noexcept {
        const auto cb = callback.exchange(nullptr, std::memory_order_acq_rel);
        if (!cb || !vm) return;
        try {
            Env e(vm);
            try {
                const LocalRef cls(e, required(e, e->FindClass("java/lang/Runnable")));
                e->CallVoidMethod(cb, required(e, e->GetMethodID(cls, "run", "()V")));
                if (e->ExceptionCheck()) e->ExceptionClear();
            } catch (...) {
                if (e->ExceptionCheck()) e->ExceptionClear();
            }
            e->DeleteGlobalRef(cb);
        } catch (...) {}
    }

    ~GpuBufferRelease() { release_ref(); }
};

struct GpuControl {
    JavaVM* vm = nullptr;
    ASurfaceControl* control = nullptr;
    std::mutex mutex;
    std::deque<std::shared_ptr<GpuBufferRelease>> pending;
    bool destroyed = false;

    ~GpuControl() {
        if (control) {
            if (KOVA_ANDROID_API29_AVAILABLE()) ASurfaceControl_release(control);
        }
    }
};

using GpuControlHandle = std::shared_ptr<GpuControl>;

struct GpuControlTable {
    std::mutex mutex;
    std::unordered_map<jlong, GpuControlHandle> entries;
    int64_t next_id = 1;

    jlong insert(GpuControlHandle state) {
        const std::lock_guard lk(mutex);
        jlong id = 0;
        do {
            if (next_id <= 0) next_id = 1;
            id = static_cast<jlong>(next_id++);
        } while (entries.find(id) != entries.end());
        entries.emplace(id, std::move(state));
        return id;
    }

    GpuControlHandle lookup(jlong handle) {
        if (handle <= 0) return {};
        const std::lock_guard lk(mutex);
        const auto it = entries.find(handle);
        return it != entries.end() ? it->second : GpuControlHandle{};
    }

    GpuControlHandle revoke(jlong handle) {
        if (handle <= 0) return {};
        const std::lock_guard lk(mutex);
        const auto it = entries.find(handle);
        if (it == entries.end()) return {};
        auto state = std::move(it->second);
        entries.erase(it);
        return state;
    }
};

GpuControlTable& gpu_control_table() {
    static auto* table = new GpuControlTable();
    return *table;
}

void wait_fence(int fence) noexcept {
    pollfd pfd{fence, POLLIN, 0};
    while (fence_poll(&pfd, 1, -1) < 0 && errno == EINTR) {}
    fence_close(fence);
}

void complete_after_release(int fence, std::vector<std::shared_ptr<GpuBufferRelease>> rels) noexcept {
    try {
        const bool any = std::any_of(rels.begin(), rels.end(), [](const auto& r) { return r && r->has_callback(); });
        if (!any) {
            if (fence >= 0) fence_close(fence);
            return;
        }
        const auto finish = [rels = std::move(rels)]() noexcept {
            for (const auto& r : rels) {
                if (r) r->complete();
            }
        };
        if (fence < 0) {
            finish();
            return;
        }
        try {
            std::thread([fence, finish] {
                wait_fence(fence);
                finish();
            }).detach();
        } catch (...) {
            wait_fence(fence);
            finish();
        }
    } catch (...) {
        if (fence >= 0) fence_close(fence);
    }
}

struct PresentCompletion {
    GpuControlHandle state;
    std::shared_ptr<GpuBufferRelease> previous;
};

struct DestroyCompletion {
    GpuControlHandle state;
    std::vector<std::shared_ptr<GpuBufferRelease>> pending;
};

void present_complete(void* ctx, ASurfaceTransactionStats* stats) noexcept {
    try {
        std::unique_ptr<PresentCompletion> c(static_cast<PresentCompletion*>(ctx));
        if (!c || !c->state || !c->previous) return;
        int fence = -1;
        if (KOVA_ANDROID_API29_AVAILABLE()) {
            fence = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, c->state->control);
        }
        {
            const std::lock_guard lk(c->state->mutex);
            auto& q = c->state->pending;
            if (auto it = std::find(q.begin(), q.end(), c->previous); it != q.end()) q.erase(it);
        }
        std::vector<std::shared_ptr<GpuBufferRelease>> rels;
        try {
            rels.push_back(std::move(c->previous));
        } catch (...) {
            if (fence >= 0) wait_fence(fence);
            if (c->previous) c->previous->complete();
            return;
        }
        complete_after_release(fence, std::move(rels));
    } catch (...) {}
}

void destroy_complete(void* ctx, ASurfaceTransactionStats* stats) noexcept {
    try {
        std::unique_ptr<DestroyCompletion> c(static_cast<DestroyCompletion*>(ctx));
        if (!c || !c->state) return;
        int fence = -1;
        if (KOVA_ANDROID_API29_AVAILABLE()) {
            fence = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, c->state->control);
        }
        complete_after_release(fence, std::move(c->pending));
    } catch (...) {}
}

} // namespace

std::unique_ptr<AndroidNativeHost> attach_android_view(JNIEnv* env, jobject view) {
    if (!view) throw std::invalid_argument("missing KovaView");
    auto b = std::make_shared<Binding>();
    if (env->GetJavaVM(&b->vm) != JNI_OK) throw std::runtime_error("cannot get Android JVM");
    b->view = required(env, env->NewGlobalRef(view));
    const LocalRef vcls(env, required(env, env->GetObjectClass(view)));
    const LocalRef mcls(env, required(env, env->FindClass("org/kova/ui/KovaTextMeasure")));
    const LocalRef ccls(env, required(env, env->FindClass("org/kova/ui/KovaConfirmation")));
    b->measurer = static_cast<jclass>(required(env, env->NewGlobalRef(mcls)));
    b->submit = method(env, vcls, "submitKovaFrame", "(Ljava/nio/ByteBuffer;)V");
    b->measure = required(env, env->GetStaticMethodID(mcls, "measure", "([BIFF)[F"));
    b->editing = method(env, vcls, "isHumanEditing", "()Z");
    b->marked = method(env, vcls, "hasMarkedText", "()Z");
    b->confirm = method(env, vcls, "beginConfirmation", "([B)Lorg/kova/ui/KovaConfirmation;");
    b->await = method(env, ccls, "await", "(J)I");
    b->cancel = method(env, ccls, "cancel", "()V");
    b->run_on_ui = method(env, vcls, "runOnUiThreadAndWait", "(J)V");
    return std::make_unique<AndroidNativeHost>(AndroidHostPlatform{
        .submit = [b](auto bytes) {
            Env e(b->vm);
            submit(e, b->view, b->submit, bytes);
        },
        .measure = [b](std::string_view text, uint32_t font, float size, float width) {
            Env e(b->vm);
            const LocalRef val(e, utf8(e, text));
            const LocalRef met(e, static_cast<jfloatArray>(required(
                e, e->CallStaticObjectMethod(b->measurer, b->measure, static_cast<jbyteArray>(val), jint(font), size, width))));
            jfloat s[3];
            e->GetFloatArrayRegion(met, 0, 3, s);
            checked(e);
            return ui::ShapedText{s[0], s[1], static_cast<size_t>(s[2])};
        },
        .human_editing = [b] {
            Env e(b->vm);
            const auto v = e->CallBooleanMethod(b->view, b->editing);
            checked(e);
            return v == JNI_TRUE;
        },
        .has_marked_text = [b] {
            Env e(b->vm);
            const auto v = e->CallBooleanMethod(b->view, b->marked);
            checked(e);
            return v == JNI_TRUE;
        },
        .confirm = [b](auto prompt, auto deadline, std::stop_token cancel) {
            using namespace std::chrono;
            if (cancel.stop_requested()) return ui::AgentDecision::Cancel;
            if (deadline <= steady_clock::now()) return ui::AgentDecision::Deny;
            Env e(b->vm);
            const LocalRef msg(e, utf8(e, prompt));
            const LocalRef ticket(e, required(e, e->CallObjectMethod(b->view, b->confirm, static_cast<jbyteArray>(msg))));
            while (!cancel.stop_requested()) {
                const auto rem = ceil<milliseconds>(deadline - steady_clock::now());
                if (rem <= milliseconds::zero()) break;
                const auto res = e->CallIntMethod(
                    static_cast<jobject>(ticket), b->await, static_cast<jlong>(std::min(rem, milliseconds(25)).count()));
                checked(e);
                if (res != -1) return res == 1 ? ui::AgentDecision::Allow : ui::AgentDecision::Deny;
            }
            e->CallVoidMethod(ticket, b->cancel);
            checked(e);
            return cancel.stop_requested() ? ui::AgentDecision::Cancel : ui::AgentDecision::Deny;
        },
        .run_on_ui = [b](const std::function<void()>& fn) {
            UiCallback cb{&fn};
            Env e(b->vm);
            e->CallVoidMethod(b->view, b->run_on_ui, static_cast<jlong>(reinterpret_cast<intptr_t>(&cb)));
            checked(e);
            if (cb.failure) std::rethrow_exception(cb.failure);
        },
    });
}

jobject android_hatch(JNIEnv* env, jobject view, ui::NodeId id) {
    if (!view) return nullptr;
    const LocalRef cls(env, required(env, env->GetObjectClass(view)));
    const auto res = env->CallObjectMethod(view, method(env, cls, "nativeViewOf", "(I)Landroid/view/View;"), jint(id));
    checked(env);
    return res;
}

} // namespace kova::ui_host

extern "C" JNIEXPORT void JNICALL Java_org_kova_ui_KovaView_nativeRunDispatch(JNIEnv*, jobject, jlong cb) {
    try {
        auto* ui = reinterpret_cast<kova::ui_host::UiCallback*>(cb);
        if (ui && ui->dispatch) {
            try {
                (*ui->dispatch)();
            } catch (...) {
                ui->failure = std::current_exception();
            }
        }
    } catch (...) {}
}

extern "C" JNIEXPORT void JNICALL Java_org_kova_ui_KovaView_nativeMountBatch(JNIEnv* env, jobject view, jobject batch) {
    using namespace kova::ui_host;
    try {
        if (!env) return;
        if (!view) throw std::invalid_argument("missing KovaView");
        if (!batch) throw std::invalid_argument("MountBatch requires a direct ByteBuffer");
        const auto* data = static_cast<const std::byte*>(env->GetDirectBufferAddress(batch));
        const auto size = env->GetDirectBufferCapacity(batch);
        if (!data || size < 0) throw std::invalid_argument("MountBatch requires a direct ByteBuffer");
        const LocalRef cls(env, required(env, env->GetObjectClass(view)));
        const auto mid = method(env, cls, "submitKovaFrame", "(Ljava/nio/ByteBuffer;)V");
        AndroidNativeHost host({
            .submit = [&](auto bytes) { submit(env, view, mid, bytes); },
            .measure = [](auto, auto, auto, auto) { return kova::ui::ShapedText{}; },
        });
        host.apply(kova::ui::MountBatch({data, static_cast<size_t>(size)}));
    } catch (...) {
        translate_jni_exception(env, "java/lang/IllegalArgumentException");
    }
}

extern "C" JNIEXPORT jlong JNICALL Java_org_kova_ui_KovaGpuView_nativeCreateControl(JNIEnv* env, jobject, jobject surface) {
    using namespace kova::ui_host;
    try {
        if (!env || !surface) return 0;
        if (KOVA_ANDROID_API29_AVAILABLE()) {
            auto* win = ANativeWindow_fromSurface(env, surface);
            if (!win) return 0;
            struct WinGuard {
                ANativeWindow* w;
                ~WinGuard() { if (w) ANativeWindow_release(w); }
            } win_guard{win};
            JavaVM* vm = nullptr;
            if (env->GetJavaVM(&vm) != JNI_OK || !vm) return 0;
            auto st = std::make_shared<GpuControl>();
            st->vm = vm;
            auto* ctrl = ASurfaceControl_createFromWindow(win, "Kova GpuView");
            if (!ctrl) return 0;
            st->control = ctrl;
            return gpu_control_table().insert(std::move(st));
        }
        return 0;
    } catch (...) {
        translate_jni_exception(env);
        return 0;
    }
}

extern "C" JNIEXPORT void JNICALL Java_org_kova_ui_KovaGpuView_nativeDestroyControl(JNIEnv*, jobject, jlong handle) {
    using namespace kova::ui_host;
    try {
        if (KOVA_ANDROID_API29_AVAILABLE()) {
            const auto st = gpu_control_table().revoke(handle);
            if (!st || !st->control) return;
            std::deque<std::shared_ptr<GpuBufferRelease>> drained;
            {
                const std::lock_guard lk(st->mutex);
                if (st->destroyed) return;
                st->destroyed = true;
                drained.swap(st->pending);
            }
            std::vector<std::shared_ptr<GpuBufferRelease>> pending;
            try {
                pending.assign(std::make_move_iterator(drained.begin()), std::make_move_iterator(drained.end()));
            } catch (...) {
                for (auto& r : drained) {
                    if (r) r->complete();
                }
                return;
            }
            auto* tx = ASurfaceTransaction_create();
            if (!tx) {
                complete_after_release(-1, std::move(pending));
                return;
            }
            auto* dc = new (std::nothrow) DestroyCompletion{st, {}};
            if (!dc) {
                ASurfaceTransaction_reparent(tx, st->control, nullptr);
                ASurfaceTransaction_apply(tx);
                ASurfaceTransaction_delete(tx);
                complete_after_release(-1, std::move(pending));
                return;
            }
            dc->pending = std::move(pending);
            ASurfaceTransaction_setOnComplete(tx, dc, destroy_complete);
            ASurfaceTransaction_reparent(tx, st->control, nullptr);
            ASurfaceTransaction_apply(tx);
            ASurfaceTransaction_delete(tx);
        }
    } catch (...) {
        // Never allow any C++ exception to cross the JNI boundary.
    }
}

extern "C" JNIEXPORT jboolean JNICALL Java_org_kova_ui_KovaGpuView_nativePresent(
    JNIEnv* env, jobject, jlong handle, jobject buffer, jint fence, jint width, jint height, jobject released) {
    using namespace kova::ui_host;
    try {
        if (!env || !buffer) return JNI_FALSE;
        if (KOVA_ANDROID_API29_AVAILABLE()) {
            const auto st = gpu_control_table().lookup(handle);
            if (!st || !st->control || width <= 0 || height <= 0) return JNI_FALSE;
#ifdef KOVA_ANDROID_JNI_TEST_STUBS
            if (g_test_after_present_lookup) g_test_after_present_lookup();
#endif
            auto* hw = AHardwareBuffer_fromHardwareBuffer(env, buffer);
            if (!hw) return JNI_FALSE;
            AHardwareBuffer_Desc d{};
            AHardwareBuffer_describe(hw, &d);
            if (!d.width || !d.height || d.width > INT32_MAX || d.height > INT32_MAX ||
                !(d.usage & AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE)) return JNI_FALSE;
            int fd = fence < 0 ? -1 : fence_dup(fence);
            if (fence >= 0 && fd < 0) return JNI_FALSE;
            struct FdGuard {
                int& fd;
                ~FdGuard() { if (fd >= 0) fence_close(fd); }
            } fd_guard{fd};
            auto* tx = ASurfaceTransaction_create();
            if (!tx) return JNI_FALSE;
            struct TxGuard {
                ASurfaceTransaction* tx;
                ~TxGuard() { if (tx) ASurfaceTransaction_delete(tx); }
            } tx_guard{tx};
            auto rel = std::make_shared<GpuBufferRelease>();
            rel->vm = st->vm;
            if (released) {
                const auto ref = env->NewGlobalRef(released);
                if (env->ExceptionCheck() || !ref) {
                    if (env->ExceptionCheck()) env->ExceptionClear();
                    if (ref) env->DeleteGlobalRef(ref);
                    return JNI_FALSE;
                }
                rel->callback.store(ref, std::memory_order_release);
            }
            {
                const std::lock_guard lk(st->mutex);
                if (st->destroyed) {
                    rel->release_ref(env);
                    return JNI_FALSE;
                }
                auto prev = st->pending.empty() ? nullptr : st->pending.back();
                auto pc = std::make_unique<PresentCompletion>(PresentCompletion{st, std::move(prev)});
                st->pending.push_back(rel);
                ASurfaceTransaction_setGeometry(
                    tx, st->control, ARect{0, 0, int32_t(d.width), int32_t(d.height)}, ARect{0, 0, width, height}, 0);
                ASurfaceTransaction_setBuffer(tx, st->control, hw, fd);
                fd = -1;
                ASurfaceTransaction_setVisibility(tx, st->control, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
                ASurfaceTransaction_setOnComplete(tx, pc.release(), present_complete);
                ASurfaceTransaction_apply(tx);
            }
            return JNI_TRUE;
        }
        return JNI_FALSE;
    } catch (...) {
        translate_jni_exception(env);
        return JNI_FALSE;
    }
}

extern "C" JNIEXPORT jbyteArray JNICALL Java_org_kova_ui_KovaView_nativeAccessibilityTreeJson(
    JNIEnv* env, jobject, jlong host_ptr) {
    using namespace kova::ui_host;
    try {
        if (!env || !host_ptr) return nullptr;
        auto* h = reinterpret_cast<AndroidNativeHost*>(host_ptr);
#ifdef KOVA_ANDROID_JNI_TEST_STUBS
        if (g_test_ax_tree_hook) g_test_ax_tree_hook();
#endif
        return utf8(env, h->accessibility_tree_json());
    } catch (...) {
        translate_jni_exception(env);
        return nullptr;
    }
}

extern "C" JNIEXPORT jbyteArray JNICALL Java_org_kova_ui_KovaView_nativeVirtualAxSubtree(
    JNIEnv* env, jobject, jlong host_ptr, jint node_id) {
    using namespace kova::ui_host;
    try {
        if (!env || !host_ptr) return nullptr;
        auto* h = reinterpret_cast<AndroidNativeHost*>(host_ptr);
#ifdef KOVA_ANDROID_JNI_TEST_STUBS
        if (g_test_virtual_ax_hook) g_test_virtual_ax_hook();
#endif
        const auto kids = h->virtual_ax_children(static_cast<kova::ui::NodeId>(node_id));
        std::string out;
        for (const auto& k : kids) {
            const auto& d = k.descriptor;
            out += d.stable_key;
            out.push_back('\t');
            out += std::to_string(uint32_t(d.role));
            out.push_back('\t');
            out += d.label;
            out.push_back('\t');
            out += d.value;
            out.push_back('\t');
            out += std::to_string(int(d.bounds_in_surface.x));
            out.push_back('\t');
            out += std::to_string(int(d.bounds_in_surface.y));
            out.push_back('\t');
            out += std::to_string(int(d.bounds_in_surface.w));
            out.push_back('\t');
            out += std::to_string(int(d.bounds_in_surface.h));
            out.push_back('\t');
            out += std::to_string(d.metadata.heading_level.value_or(0));
            out.push_back('\n');
        }
        return utf8(env, out);
    } catch (...) {
        translate_jni_exception(env);
        return nullptr;
    }
}
