cmake_minimum_required(VERSION 3.22)
project(kova_android LANGUAGES C CXX)

set(KOVA_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." CACHE PATH "Kova UI source tree")

add_library(kova_android SHARED
    "${KOVA_SOURCE_ROOT}/src/ui_host/android/android_host.cpp"
    "${KOVA_SOURCE_ROOT}/src/ui_host/android/android_jni.cpp"
    "${KOVA_SOURCE_ROOT}/src/ui_host/android/window_shell_android.cpp")
target_compile_features(kova_android PUBLIC cxx_std_20)
target_compile_options(kova_android PUBLIC -fexperimental-library)
target_link_options(kova_android PRIVATE -fexperimental-library)
target_include_directories(kova_android PUBLIC "${KOVA_SOURCE_ROOT}/include")
target_link_libraries(kova_android PRIVATE android log)

# SceneCore now comes from Kova UI. Allow embedding projects to supply
# the CMake target or an ABI-specific SDK library directory.
set(KOVA_ANDROID_UI_LIB_ROOT "" CACHE PATH "Root of the Kova UI libraries grouped by Android ABI")
if(KOVA_ANDROID_UI_LIB_ROOT AND NOT TARGET kova_ui)
    target_link_directories(kova_android PRIVATE "${KOVA_ANDROID_UI_LIB_ROOT}/${ANDROID_ABI}")
endif()
target_link_libraries(kova_android PRIVATE kova_ui)
