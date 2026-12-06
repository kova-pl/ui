#include "kova/ui_host/android_jni.hpp"

#include <android/hardware_buffer_jni.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <poll.h>
#include <thread>

namespace kova::ui_host {
namespace {

class Env {
public:
    explicit Env(JavaVM* vm) : vm_(vm) {
        const auto result = vm_->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6);
        if (result == JNI_EDETACHED) {
            if (vm_->AttachCurrentThread(&env_, nullptr) != JNI_OK)
                throw std::runtime_error("cannot attach Android engine thread");
            attached_ = true;
        } else if (result != JNI_OK) {
            throw std::runtime_error("cannot get Android JNI environment");
        }
    }
    ~Env() { if (attached_) vm_->DetachCurrentThread(); }

    JNIEnv* operator->() const { return env_; }
    operator JNIEnv*() const { return env_; }

private:
    JavaVM* vm_;
    JNIEnv* env_ = nullptr;
    bool attached_ = false;
};

template<class T> class LocalRef {
public:
    LocalRef(JNIEnv* env, T value) : env_(env), value_(value) {}
    ~LocalRef() { if (value_) env_->DeleteLocalRef(value_); }
    LocalRef(const LocalRef&) = delete;
    LocalRef& operator=(const LocalRef&) = delete;

    operator T() const { return value_; }

private:
    JNIEnv* env_;
    T value_;
};

void checked(JNIEnv* env) {
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        throw std::runtime_error("Android View rejected a JNI request");
    }
}

template<class T>
T required(JNIEnv* env, T object) {
    checked(env);
    if (!object) throw std::runtime_error("cannot resolve Android JNI binding");
    return object;
}

jbyteArray utf8(JNIEnv* env, std::string_view text) {
    if (text.size() > std::numeric_limits<jsize>::max())
        throw std::length_error("Android JNI string too large");
    const auto length = static_cast<jsize>(text.size());
    const auto bytes = required(env, env->NewByteArray(length));
    if (length) env->SetByteArrayRegion(bytes, 0, length, reinterpret_cast<const jbyte*>(text.data()));
    return bytes;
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
            Env env(vm);
            if (view) env->DeleteGlobalRef(view);
            if (measurer) env->DeleteGlobalRef(measurer);
        } catch (...) {
            // The JVM may already have shut down.
        }
    }
};

jmethodID method(JNIEnv* env, jclass type, const char* name, const char* signature) {
    return required(env, env->GetMethodID(type, name, signature));
}

void submit(JNIEnv* env, jobject view, jmethodID method, std::span<const std::byte> bytes) {
    const LocalRef buffer(env, required(env, env->NewDirectByteBuffer(
        const_cast<std::byte*>(bytes.data()), bytes.size())));
    env->CallVoidMethod(view, method, static_cast<jobject>(buffer));
    checked(env);
}

struct UiCallback {
    const std::function<void()>* dispatch = nullptr;
    std::exception_ptr failure;
};

struct GpuBufferRelease {
    JavaVM* vm = nullptr;
    jobject callback = nullptr;
    std::atomic<bool> completed{false};

    void complete() {
        if (completed.exchange(true)) return;
        if (!callback) return;
        try {
            Env env(vm);
            const auto type = required(env, env->FindClass("java/lang/Runnable"));
            const auto run = required(env, env->GetMethodID(type, "run", "()V"));
            env->CallVoidMethod(callback, run);
            if (env->ExceptionCheck()) env->ExceptionClear();
            env->DeleteGlobalRef(callback);
        } catch (...) {
            // The process may be shutting down; the producer cannot be notified.
        }
        callback = nullptr;
    }
};

struct GpuControl {
    JavaVM* vm = nullptr;
    ASurfaceControl* control = nullptr;
    std::mutex mutex;
    std::deque<std::shared_ptr<GpuBufferRelease>> pending;
    bool destroyed = false;

    ~GpuControl() {
        if (control) {
            if (__builtin_available(android 29, *)) ASurfaceControl_release(control);
        }
    }
};

using GpuControlHandle = std::shared_ptr<GpuControl>;

GpuControlHandle gpu_control(jlong handle) {
    auto* stored = reinterpret_cast<GpuControlHandle*>(handle);
    return stored ? *stored : GpuControlHandle{};
}

void complete_after_release(int fence, std::vector<std::shared_ptr<GpuBufferRelease>> releases) {
    if (releases.empty()) return;
    const auto complete = [releases = std::move(releases)] {
        for (const auto& release : releases) release->complete();
    };
    if (fence < 0) {
        complete();
        return;
    }
    try {
        std::thread([fence, complete] {
            pollfd descriptor{fence, POLLIN, 0};
            while (poll(&descriptor, 1, -1) < 0 && errno == EINTR) {
            }
            close(fence);
            complete();
        }).detach();
    } catch (...) {
        close(fence);
        complete();
    }
}

struct PresentCompletion {
    GpuControlHandle state;
    std::shared_ptr<GpuBufferRelease> previous;
};

void present_complete(void* context, ASurfaceTransactionStats* stats) {
    std::unique_ptr<PresentCompletion> completion(static_cast<PresentCompletion*>(context));
    if (!completion || !completion->previous) return;
    int fence = -1;
    if (__builtin_available(android 29, *))
        fence = ASurfaceTransactionStats_getPreviousReleaseFenceFd(
            stats, completion->state->control);
    {
        const std::lock_guard lock(completion->state->mutex);
        auto& pending = completion->state->pending;
        if (const auto found = std::find(pending.begin(), pending.end(), completion->previous);
            found != pending.end())
            pending.erase(found);
    }
    complete_after_release(fence, {completion->previous});
}

struct DestroyCompletion {
    GpuControlHandle state;
    std::vector<std::shared_ptr<GpuBufferRelease>> pending;
};

void destroy_complete(void* context, ASurfaceTransactionStats* stats) {
    std::unique_ptr<DestroyCompletion> completion(static_cast<DestroyCompletion*>(context));
    if (!completion) return;
    int fence = -1;
    if (__builtin_available(android 29, *))
        fence = ASurfaceTransactionStats_getPreviousReleaseFenceFd(
            stats, completion->state->control);
    complete_after_release(fence, std::move(completion->pending));
}

} // namespace

std::unique_ptr<AndroidNativeHost> attach_android_view(JNIEnv* env, jobject view) {
    if (!view) throw std::invalid_argument("missing KovaView");
    auto binding = std::make_shared<Binding>();
    if (env->GetJavaVM(&binding->vm) != JNI_OK) throw std::runtime_error("cannot get Android JVM");
    binding->view = required(env, env->NewGlobalRef(view));
    const LocalRef view_type(env, required(env, env->GetObjectClass(view)));
    const LocalRef measure_type(env, required(env, env->FindClass("org/kova/ui/KovaTextMeasure")));
    const LocalRef confirmation_type(env, required(env, env->FindClass("org/kova/ui/KovaConfirmation")));
    binding->measurer = static_cast<jclass>(required(env, env->NewGlobalRef(measure_type)));
    binding->submit = method(env, view_type, "submitKovaFrame", "(Ljava/nio/ByteBuffer;)V");
    binding->measure = required(env, env->GetStaticMethodID(measure_type, "measure", "([BIFF)[F"));
    binding->editing = method(env, view_type, "isHumanEditing", "()Z");
    binding->marked = method(env, view_type, "hasMarkedText", "()Z");
    binding->confirm = method(env, view_type, "beginConfirmation", "([B)Lorg/kova/ui/KovaConfirmation;");
    binding->await = method(env, confirmation_type, "await", "(J)I");
    binding->cancel = method(env, confirmation_type, "cancel", "()V");
    binding->run_on_ui = method(env, view_type, "runOnUiThreadAndWait", "(J)V");

    return std::make_unique<AndroidNativeHost>(AndroidHostPlatform{
        .submit = [binding](auto bytes) {
            Env env(binding->vm);
            submit(env, binding->view, binding->submit, bytes);
        },
        .measure = [binding](std::string_view text, uint32_t font, float size, float width) {
            Env env(binding->vm);
            const LocalRef value(env, utf8(env, text));
            const LocalRef metrics(env, static_cast<jfloatArray>(required(env,
                env->CallStaticObjectMethod(binding->measurer, binding->measure,
                                            static_cast<jbyteArray>(value), jint(font), size, width))));
            jfloat shape[3];
            env->GetFloatArrayRegion(metrics, 0, 3, shape);
            checked(env);
            return ui::ShapedText{shape[0], shape[1], static_cast<size_t>(shape[2])};
        },
        .human_editing = [binding] {
            Env env(binding->vm);
            const auto value = env->CallBooleanMethod(binding->view, binding->editing);
            checked(env);
            return value == JNI_TRUE;
        },
        .has_marked_text = [binding] {
            Env env(binding->vm);
            const auto value = env->CallBooleanMethod(binding->view, binding->marked);
            checked(env);
            return value == JNI_TRUE;
        },
        .confirm = [binding](auto prompt, auto deadline, std::stop_token cancel) {
            using namespace std::chrono;
            if (cancel.stop_requested()) return ui::AgentDecision::Cancel;
            if (deadline <= steady_clock::now()) return ui::AgentDecision::Deny;
            Env env(binding->vm);
            const LocalRef message(env, utf8(env, prompt));
            const LocalRef ticket(env, required(env, env->CallObjectMethod(
                binding->view, binding->confirm, static_cast<jbyteArray>(message))));
            while (!cancel.stop_requested()) {
                const auto remaining = ceil<milliseconds>(deadline - steady_clock::now());
                if (remaining <= milliseconds::zero()) break;
                const auto result = env->CallIntMethod(static_cast<jobject>(ticket), binding->await,
                    static_cast<jlong>(std::min(remaining, milliseconds(25)).count()));
                checked(env);
                if (result != -1) return result == 1 ? ui::AgentDecision::Allow : ui::AgentDecision::Deny;
            }
            env->CallVoidMethod(ticket, binding->cancel);
            checked(env);
            return cancel.stop_requested() ? ui::AgentDecision::Cancel : ui::AgentDecision::Deny;
        },
        .run_on_ui = [binding](const std::function<void()>& dispatch) {
            UiCallback callback{&dispatch};
            Env env(binding->vm);
            env->CallVoidMethod(binding->view, binding->run_on_ui,
                                static_cast<jlong>(reinterpret_cast<intptr_t>(&callback)));
            checked(env);
            if (callback.failure) std::rethrow_exception(callback.failure);
        },
    });
}

jobject android_hatch(JNIEnv* env, jobject view, ui::NodeId id) {
    if (!view) return nullptr;
    const LocalRef type(env, required(env, env->GetObjectClass(view)));
    const auto hatch = method(env, type, "nativeViewOf", "(I)Landroid/view/View;");
    const auto result = env->CallObjectMethod(view, hatch, jint(id));
    checked(env);
    return result;
}

} // namespace kova::ui_host

extern "C" JNIEXPORT void JNICALL Java_org_kova_ui_KovaView_nativeRunDispatch(
    JNIEnv*, jobject, jlong callback) {
    auto* ui = reinterpret_cast<kova::ui_host::UiCallback*>(callback);
    if (!ui || !ui->dispatch) return;
    try {
        (*ui->dispatch)();
    } catch (...) {
        ui->failure = std::current_exception();
    }
}

extern "C" JNIEXPORT void JNICALL Java_org_kova_ui_KovaView_nativeMountBatch(
    JNIEnv* env, jobject view, jobject batch) {
    try {
        const auto* data = static_cast<const std::byte*>(env->GetDirectBufferAddress(batch));
        const auto size = env->GetDirectBufferCapacity(batch);
        if (!data || size < 0) throw std::invalid_argument("MountBatch requires a direct ByteBuffer");

        const kova::ui_host::LocalRef type(env, kova::ui_host::required(env, env->GetObjectClass(view)));
        const auto submit = kova::ui_host::method(env, type, "submitKovaFrame", "(Ljava/nio/ByteBuffer;)V");
        kova::ui_host::AndroidNativeHost host({
            .submit = [&](auto bytes) { kova::ui_host::submit(env, view, submit, bytes); },
            .measure = [](auto, auto, auto, auto) { return kova::ui::ShapedText{}; },
        });
        host.apply(kova::ui::MountBatch({data, static_cast<size_t>(size)}));
    } catch (const std::exception& error) {
        if (auto type = env->FindClass("java/lang/IllegalArgumentException"))
            env->ThrowNew(type, error.what());
    }
}

extern "C" JNIEXPORT jlong JNICALL Java_org_kova_ui_KovaGpuView_nativeCreateControl(
    JNIEnv* env, jobject, jobject surface) {
    using namespace kova::ui_host;
    if (__builtin_available(android 29, *)) {
        auto* window = ANativeWindow_fromSurface(env, surface);
        if (!window) return 0;
        auto* control = ASurfaceControl_createFromWindow(window, "Kova GpuView");
        ANativeWindow_release(window);
        if (!control) return 0;
        JavaVM* vm = nullptr;
        if (env->GetJavaVM(&vm) != JNI_OK) {
            ASurfaceControl_release(control);
            return 0;
        }
        auto state = std::make_shared<GpuControl>();
        state->vm = vm;
        state->control = control;
        return reinterpret_cast<jlong>(new GpuControlHandle(std::move(state)));
    }
    return 0;
}

extern "C" JNIEXPORT void JNICALL Java_org_kova_ui_KovaGpuView_nativeDestroyControl(
    JNIEnv*, jobject, jlong handle) {
    using namespace kova::ui_host;
    if (__builtin_available(android 29, *)) {
        auto* stored = reinterpret_cast<GpuControlHandle*>(handle);
        if (!stored) return;
        const auto state = *stored;
        delete stored;
        if (!state || !state->control) return;
        std::vector<std::shared_ptr<GpuBufferRelease>> pending;
        {
            const std::lock_guard lock(state->mutex);
            if (state->destroyed) return;
            state->destroyed = true;
            pending.assign(state->pending.begin(), state->pending.end());
            state->pending.clear();
        }
        auto* transaction = ASurfaceTransaction_create();
        if (!transaction) {
            complete_after_release(-1, std::move(pending));
            return;
        }
        auto* completion = new DestroyCompletion{state, std::move(pending)};
        ASurfaceTransaction_setOnComplete(transaction, completion, destroy_complete);
        ASurfaceTransaction_reparent(transaction, state->control, nullptr);
        ASurfaceTransaction_apply(transaction);
        ASurfaceTransaction_delete(transaction);
    }
}

extern "C" JNIEXPORT jboolean JNICALL Java_org_kova_ui_KovaGpuView_nativePresent(
    JNIEnv* env, jobject, jlong handle, jobject buffer, jint fence, jint width, jint height,
    jobject released) {
    using namespace kova::ui_host;
    if (__builtin_available(android 29, *)) {
        const auto state = gpu_control(handle);
        if (!state || !state->control || width <= 0 || height <= 0) return JNI_FALSE;
        auto* hardware = AHardwareBuffer_fromHardwareBuffer(env, buffer);
        if (!hardware) return JNI_FALSE;
        AHardwareBuffer_Desc description{};
        AHardwareBuffer_describe(hardware, &description);
        if (description.width == 0 || description.height == 0 ||
            description.width > INT32_MAX || description.height > INT32_MAX ||
            (description.usage & AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE) == 0)
            return JNI_FALSE;
        const int owned_fence = fence < 0 ? -1 : dup(fence);
        if (fence >= 0 && owned_fence < 0) return JNI_FALSE;
        auto* transaction = ASurfaceTransaction_create();
        if (!transaction) {
            if (owned_fence >= 0) close(owned_fence);
            return JNI_FALSE;
        }
        auto release = std::make_shared<GpuBufferRelease>();
        release->vm = state->vm;
        if (released) {
            release->callback = env->NewGlobalRef(released);
            if (!release->callback) {
                if (owned_fence >= 0) close(owned_fence);
                ASurfaceTransaction_delete(transaction);
                return JNI_FALSE;
            }
        }
        PresentCompletion* completion = nullptr;
        {
            const std::lock_guard lock(state->mutex);
            if (state->destroyed) {
                if (owned_fence >= 0) close(owned_fence);
                if (release->callback) env->DeleteGlobalRef(release->callback);
                ASurfaceTransaction_delete(transaction);
                return JNI_FALSE;
            }
            auto previous = state->pending.empty() ? nullptr : state->pending.back();
            state->pending.push_back(release);
            completion = new PresentCompletion{state, std::move(previous)};
            ASurfaceTransaction_setGeometry(transaction, state->control,
                ARect{0, 0, int32_t(description.width), int32_t(description.height)},
                ARect{0, 0, width, height}, 0);
            ASurfaceTransaction_setBuffer(transaction, state->control, hardware, owned_fence);
            ASurfaceTransaction_setVisibility(transaction, state->control,
                                              ASURFACE_TRANSACTION_VISIBILITY_SHOW);
            ASurfaceTransaction_setOnComplete(transaction, completion, present_complete);
            ASurfaceTransaction_apply(transaction);
        }
        ASurfaceTransaction_delete(transaction);
        return JNI_TRUE;
    }
    return JNI_FALSE;
}
