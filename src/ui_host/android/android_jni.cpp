#include "kova/ui_host/android_jni.hpp"
#include <android/hardware_buffer_jni.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <poll.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>
namespace kova::ui_host { namespace { class Env { public: explicit Env(JavaVM* vm) : vm_(vm) {
const auto rc = vm_->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6); if (rc == JNI_EDETACHED) {
if (vm_->AttachCurrentThread(&env_, nullptr) != JNI_OK) throw std::runtime_error("cannot attach Android engine thread"); attached_ = true;
} else if (rc != JNI_OK) throw std::runtime_error("cannot get Android JNI environment"); } ~Env() { if (attached_) vm_->DetachCurrentThread(); }
JNIEnv* operator->() const { return env_; } operator JNIEnv*() const { return env_; } private: JavaVM* vm_; JNIEnv* env_ = nullptr; bool attached_ = false; };
template <class T> class LocalRef { public: LocalRef(JNIEnv* env, T v) : env_(env), v_(v) {} ~LocalRef() { if (v_) env_->DeleteLocalRef(v_); }
LocalRef(const LocalRef&) = delete; LocalRef& operator=(const LocalRef&) = delete; operator T() const { return v_; } private: JNIEnv* env_; T v_; };
void checked(JNIEnv* env) { if (env->ExceptionCheck()) { env->ExceptionClear(); throw std::runtime_error("Android View rejected a JNI request"); } }
template <class T> T required(JNIEnv* env, T obj) { checked(env); if (!obj) throw std::runtime_error("cannot resolve Android JNI binding"); return obj; }
jbyteArray utf8(JNIEnv* env, std::string_view text) {
if (text.size() > size_t(std::numeric_limits<jsize>::max())) throw std::length_error("Android JNI string too large");
const auto len = static_cast<jsize>(text.size()); const auto bytes = required(env, env->NewByteArray(len));
if (len) env->SetByteArrayRegion(bytes, 0, len, reinterpret_cast<const jbyte*>(text.data())); return bytes; }
jmethodID method(JNIEnv* env, jclass cls, const char* n, const char* s) { return required(env, env->GetMethodID(cls, n, s)); }
void submit(JNIEnv* env, jobject view, jmethodID mid, std::span<const std::byte> bytes) {
const LocalRef buf(env, required(env, env->NewDirectByteBuffer(const_cast<std::byte*>(bytes.data()), bytes.size())));
env->CallVoidMethod(view, mid, static_cast<jobject>(buf)); checked(env); } struct Binding { JavaVM* vm = nullptr; jobject view = nullptr; jclass measurer = nullptr;
jmethodID submit = nullptr, measure = nullptr, editing = nullptr, marked = nullptr, confirm = nullptr;
jmethodID await = nullptr, cancel = nullptr, run_on_ui = nullptr; ~Binding() { if (!vm) return;
try { Env e(vm); if (view) e->DeleteGlobalRef(view); if (measurer) e->DeleteGlobalRef(measurer); } catch (...) {} } };
struct UiCallback { const std::function<void()>* dispatch = nullptr; std::exception_ptr failure; }; struct GpuBufferRelease {
JavaVM* vm = nullptr; std::atomic<jobject> callback{nullptr};
bool has_callback() const noexcept { return callback.load(std::memory_order_acquire) != nullptr; }
void release_ref(JNIEnv* env = nullptr) noexcept { const auto cb = callback.exchange(nullptr, std::memory_order_acq_rel); if (!cb) return;
if (env) { env->DeleteGlobalRef(cb); return; } if (!vm) return; try { Env e(vm); e->DeleteGlobalRef(cb); } catch (...) {} }
void complete() noexcept { const auto cb = callback.exchange(nullptr, std::memory_order_acq_rel); if (!cb || !vm) return; try { Env e(vm);
try { const LocalRef cls(e, required(e, e->FindClass("java/lang/Runnable"))); e->CallVoidMethod(cb, required(e, e->GetMethodID(cls, "run", "()V")));
if (e->ExceptionCheck()) e->ExceptionClear(); } catch (...) { if (e->ExceptionCheck()) e->ExceptionClear(); } e->DeleteGlobalRef(cb); } catch (...) {} }
~GpuBufferRelease() { release_ref(); } }; struct GpuControl {
JavaVM* vm = nullptr; ASurfaceControl* control = nullptr; std::mutex mutex; std::deque<std::shared_ptr<GpuBufferRelease>> pending; bool destroyed = false;
~GpuControl() { if (control) { if (__builtin_available(android 29, *)) ASurfaceControl_release(control); } } }; using GpuControlHandle = std::shared_ptr<GpuControl>;
GpuControlHandle gpu_control(jlong h) { auto* p = reinterpret_cast<GpuControlHandle*>(h); return p ? *p : GpuControlHandle{}; }
void wait_fence(int fence) noexcept { pollfd pfd{fence, POLLIN, 0}; while (poll(&pfd, 1, -1) < 0 && errno == EINTR) {} close(fence); }
void complete_after_release(int fence, std::vector<std::shared_ptr<GpuBufferRelease>> rels) {
const bool any = std::any_of(rels.begin(), rels.end(), [](const auto& r) { return r && r->has_callback(); });
if (!any) { if (fence >= 0) close(fence); return; }
const auto finish = [rels = std::move(rels)] { for (const auto& r : rels) if (r) r->complete(); }; if (fence < 0) { finish(); return; }
try { std::thread([fence, finish] { wait_fence(fence); finish(); }).detach(); } catch (...) { wait_fence(fence); finish(); } }
struct PresentCompletion { GpuControlHandle state; std::shared_ptr<GpuBufferRelease> previous; };
struct DestroyCompletion { GpuControlHandle state; std::vector<std::shared_ptr<GpuBufferRelease>> pending; };
void present_complete(void* ctx, ASurfaceTransactionStats* stats) { std::unique_ptr<PresentCompletion> c(static_cast<PresentCompletion*>(ctx));
if (!c || !c->previous) return; int fence = -1;
if (__builtin_available(android 29, *)) fence = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, c->state->control);
{ const std::lock_guard lk(c->state->mutex); auto& q = c->state->pending; if (auto it = std::find(q.begin(), q.end(), c->previous); it != q.end()) q.erase(it); }
complete_after_release(fence, {c->previous}); } void destroy_complete(void* ctx, ASurfaceTransactionStats* stats) {
std::unique_ptr<DestroyCompletion> c(static_cast<DestroyCompletion*>(ctx)); if (!c) return; int fence = -1;
if (__builtin_available(android 29, *)) fence = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, c->state->control);
complete_after_release(fence, std::move(c->pending)); } } std::unique_ptr<AndroidNativeHost> attach_android_view(JNIEnv* env, jobject view) {
if (!view) throw std::invalid_argument("missing KovaView"); auto b = std::make_shared<Binding>();
if (env->GetJavaVM(&b->vm) != JNI_OK) throw std::runtime_error("cannot get Android JVM"); b->view = required(env, env->NewGlobalRef(view));
const LocalRef vcls(env, required(env, env->GetObjectClass(view))); const LocalRef mcls(env, required(env, env->FindClass("org/kova/ui/KovaTextMeasure")));
const LocalRef ccls(env, required(env, env->FindClass("org/kova/ui/KovaConfirmation"))); b->measurer = static_cast<jclass>(required(env, env->NewGlobalRef(mcls)));
b->submit = method(env, vcls, "submitKovaFrame", "(Ljava/nio/ByteBuffer;)V"); b->measure = required(env, env->GetStaticMethodID(mcls, "measure", "([BIFF)[F"));
b->editing = method(env, vcls, "isHumanEditing", "()Z"); b->marked = method(env, vcls, "hasMarkedText", "()Z");
b->confirm = method(env, vcls, "beginConfirmation", "([B)Lorg/kova/ui/KovaConfirmation;"); b->await = method(env, ccls, "await", "(J)I");
b->cancel = method(env, ccls, "cancel", "()V"); b->run_on_ui = method(env, vcls, "runOnUiThreadAndWait", "(J)V");
return std::make_unique<AndroidNativeHost>(AndroidHostPlatform{ .submit = [b](auto bytes) { Env e(b->vm); submit(e, b->view, b->submit, bytes); },
.measure = [b](std::string_view text, uint32_t font, float size, float width) { Env e(b->vm); const LocalRef val(e, utf8(e, text));
const LocalRef met(e, static_cast<jfloatArray>(required(e,
e->CallStaticObjectMethod(b->measurer, b->measure, static_cast<jbyteArray>(val), jint(font), size, width))));
jfloat s[3]; e->GetFloatArrayRegion(met, 0, 3, s); checked(e); return ui::ShapedText{s[0], s[1], static_cast<size_t>(s[2])}; },
.human_editing = [b] { Env e(b->vm); const auto v = e->CallBooleanMethod(b->view, b->editing); checked(e); return v == JNI_TRUE; },
.has_marked_text = [b] { Env e(b->vm); const auto v = e->CallBooleanMethod(b->view, b->marked); checked(e); return v == JNI_TRUE; },
.confirm = [b](auto prompt, auto deadline, std::stop_token cancel) { using namespace std::chrono; if (cancel.stop_requested()) return ui::AgentDecision::Cancel;
if (deadline <= steady_clock::now()) return ui::AgentDecision::Deny; Env e(b->vm); const LocalRef msg(e, utf8(e, prompt));
const LocalRef ticket(e, required(e, e->CallObjectMethod(b->view, b->confirm, static_cast<jbyteArray>(msg)))); while (!cancel.stop_requested()) {
const auto rem = ceil<milliseconds>(deadline - steady_clock::now()); if (rem <= milliseconds::zero()) break;
const auto res = e->CallIntMethod(static_cast<jobject>(ticket), b->await, static_cast<jlong>(std::min(rem, milliseconds(25)).count())); checked(e);
if (res != -1) return res == 1 ? ui::AgentDecision::Allow : ui::AgentDecision::Deny; } e->CallVoidMethod(ticket, b->cancel); checked(e);
return cancel.stop_requested() ? ui::AgentDecision::Cancel : ui::AgentDecision::Deny; }, .run_on_ui = [b](const std::function<void()>& fn) {
UiCallback cb{&fn}; Env e(b->vm); e->CallVoidMethod(b->view, b->run_on_ui, static_cast<jlong>(reinterpret_cast<intptr_t>(&cb)));
checked(e); if (cb.failure) std::rethrow_exception(cb.failure); }, }); } jobject android_hatch(JNIEnv* env, jobject view, ui::NodeId id) { if (!view) return nullptr;
const LocalRef cls(env, required(env, env->GetObjectClass(view)));
const auto res = env->CallObjectMethod(view, method(env, cls, "nativeViewOf", "(I)Landroid/view/View;"), jint(id)); checked(env); return res; } }
extern "C" JNIEXPORT void JNICALL Java_org_kova_ui_KovaView_nativeRunDispatch(JNIEnv*, jobject, jlong cb) {
auto* ui = reinterpret_cast<kova::ui_host::UiCallback*>(cb);
if (ui && ui->dispatch) { try { (*ui->dispatch)(); } catch (...) { ui->failure = std::current_exception(); } } }
extern "C" JNIEXPORT void JNICALL Java_org_kova_ui_KovaView_nativeMountBatch(JNIEnv* env, jobject view, jobject batch) { try {
const auto* data = static_cast<const std::byte*>(env->GetDirectBufferAddress(batch)); const auto size = env->GetDirectBufferCapacity(batch);
if (!data || size < 0) throw std::invalid_argument("MountBatch requires a direct ByteBuffer");
const kova::ui_host::LocalRef cls(env, kova::ui_host::required(env, env->GetObjectClass(view)));
const auto mid = kova::ui_host::method(env, cls, "submitKovaFrame", "(Ljava/nio/ByteBuffer;)V"); kova::ui_host::AndroidNativeHost host({
.submit = [&](auto bytes) { kova::ui_host::submit(env, view, mid, bytes); }, .measure = [](auto, auto, auto, auto) { return kova::ui::ShapedText{}; }, });
host.apply(kova::ui::MountBatch({data, static_cast<size_t>(size)})); } catch (const std::exception& err) {
if (const kova::ui_host::LocalRef cls(env, env->FindClass("java/lang/IllegalArgumentException")); cls) env->ThrowNew(cls, err.what()); } }
extern "C" JNIEXPORT jlong JNICALL Java_org_kova_ui_KovaGpuView_nativeCreateControl(JNIEnv* env, jobject, jobject surface) { using namespace kova::ui_host;
if (__builtin_available(android 29, *)) { auto* win = ANativeWindow_fromSurface(env, surface); if (!win) return 0;
auto* ctrl = ASurfaceControl_createFromWindow(win, "Kova GpuView"); ANativeWindow_release(win); if (!ctrl) return 0; JavaVM* vm = nullptr;
if (env->GetJavaVM(&vm) != JNI_OK) { ASurfaceControl_release(ctrl); return 0; } auto st = std::make_shared<GpuControl>(); st->vm = vm; st->control = ctrl;
return reinterpret_cast<jlong>(new GpuControlHandle(std::move(st))); } return 0; }
extern "C" JNIEXPORT void JNICALL Java_org_kova_ui_KovaGpuView_nativeDestroyControl(JNIEnv*, jobject, jlong handle) { using namespace kova::ui_host;
if (__builtin_available(android 29, *)) { auto* stored = reinterpret_cast<GpuControlHandle*>(handle); if (!stored) return; const auto st = *stored; delete stored;
if (!st || !st->control) return; std::vector<std::shared_ptr<GpuBufferRelease>> pending;
{ const std::lock_guard lk(st->mutex); if (st->destroyed) return; st->destroyed = true; pending.assign(st->pending.begin(), st->pending.end()); st->pending.clear(); }
auto* tx = ASurfaceTransaction_create(); if (!tx) { complete_after_release(-1, std::move(pending)); return; }
ASurfaceTransaction_setOnComplete(tx, new DestroyCompletion{st, std::move(pending)}, destroy_complete); ASurfaceTransaction_reparent(tx, st->control, nullptr);
ASurfaceTransaction_apply(tx); ASurfaceTransaction_delete(tx); } } extern "C" JNIEXPORT jboolean JNICALL Java_org_kova_ui_KovaGpuView_nativePresent(
JNIEnv* env, jobject, jlong handle, jobject buffer, jint fence, jint width, jint height, jobject released) { using namespace kova::ui_host;
if (__builtin_available(android 29, *)) { const auto st = gpu_control(handle); if (!st || !st->control || width <= 0 || height <= 0) return JNI_FALSE;
auto* hw = AHardwareBuffer_fromHardwareBuffer(env, buffer); if (!hw) return JNI_FALSE; AHardwareBuffer_Desc d{}; AHardwareBuffer_describe(hw, &d);
if (!d.width || !d.height || d.width > INT32_MAX || d.height > INT32_MAX || !(d.usage & AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE)) return JNI_FALSE;
const int fd = fence < 0 ? -1 : dup(fence); if (fence >= 0 && fd < 0) return JNI_FALSE; auto* tx = ASurfaceTransaction_create();
if (!tx) { if (fd >= 0) close(fd); return JNI_FALSE; } auto rel = std::make_shared<GpuBufferRelease>(); rel->vm = st->vm; if (released) {
const auto ref = env->NewGlobalRef(released); if (!ref) { if (fd >= 0) close(fd); ASurfaceTransaction_delete(tx); return JNI_FALSE; }
rel->callback.store(ref, std::memory_order_release); } {
const std::lock_guard lk(st->mutex); if (st->destroyed) { if (fd >= 0) close(fd); rel->release_ref(env);
ASurfaceTransaction_delete(tx); return JNI_FALSE; } auto prev = st->pending.empty() ? nullptr : st->pending.back();
auto pc = std::make_unique<PresentCompletion>(PresentCompletion{st, std::move(prev)}); st->pending.push_back(rel);
ASurfaceTransaction_setGeometry(tx, st->control, ARect{0, 0, int32_t(d.width), int32_t(d.height)}, ARect{0, 0, width, height}, 0);
ASurfaceTransaction_setBuffer(tx, st->control, hw, fd); ASurfaceTransaction_setVisibility(tx, st->control, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
ASurfaceTransaction_setOnComplete(tx, pc.release(), present_complete); ASurfaceTransaction_apply(tx); } ASurfaceTransaction_delete(tx);
return JNI_TRUE; } return JNI_FALSE; }
extern "C" JNIEXPORT jbyteArray JNICALL Java_org_kova_ui_KovaView_nativeAccessibilityTreeJson(JNIEnv* env, jobject, jlong host_ptr) {
auto* h = reinterpret_cast<kova::ui_host::AndroidNativeHost*>(host_ptr); return h ? kova::ui_host::utf8(env, h->accessibility_tree_json()) : nullptr; }
extern "C" JNIEXPORT jbyteArray JNICALL Java_org_kova_ui_KovaView_nativeVirtualAxSubtree(JNIEnv* env, jobject, jlong host_ptr, jint node_id) {
auto* h = reinterpret_cast<kova::ui_host::AndroidNativeHost*>(host_ptr); if (!h) return nullptr;
const auto kids = h->virtual_ax_children(static_cast<kova::ui::NodeId>(node_id)); std::string out;
for (const auto& k : kids) { const auto& d = k.descriptor; out += d.stable_key; out.push_back('\t'); out += std::to_string(uint32_t(d.role)); out.push_back('\t');
out += d.label; out.push_back('\t'); out += d.value; out.push_back('\t'); out += std::to_string(int(d.bounds_in_surface.x)); out.push_back('\t');
out += std::to_string(int(d.bounds_in_surface.y)); out.push_back('\t'); out += std::to_string(int(d.bounds_in_surface.w)); out.push_back('\t');
out += std::to_string(int(d.bounds_in_surface.h)); out.push_back('\t'); out += std::to_string(d.metadata.heading_level.value_or(0)); out.push_back('\n'); }
return kova::ui_host::utf8(env, out); }
