#pragma once

#include "kova/ui_host/android_host.hpp"

#include <jni.h>

namespace kova::ui_host {

[[nodiscard]] std::unique_ptr<AndroidNativeHost> attach_android_view(JNIEnv* env, jobject kova_view);
[[nodiscard]] jobject android_hatch(JNIEnv* env, jobject kova_view, ui::NodeId id);

} // namespace kova::ui_host
