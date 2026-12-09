cmake_minimum_required(VERSION 3.22)
project(kova_android LANGUAGES C CXX)

set(KOVA_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." CACHE PATH "Kova UI source tree")
set(KOVA_ANDROID_ICU_ROOT "" CACHE PATH "Directory of ICU installations for each Android ABI")

add_library(kova_android SHARED
    "${KOVA_SOURCE_ROOT}/src/ui_host/android/android_host.cpp"
    "${KOVA_SOURCE_ROOT}/src/ui_host/android/android_jni.cpp")
target_compile_features(kova_android PUBLIC cxx_std_20)
target_compile_options(kova_android PUBLIC -fexperimental-library)
target_link_options(kova_android PRIVATE -fexperimental-library)
target_include_directories(kova_android PUBLIC "${KOVA_SOURCE_ROOT}/include" "${KOVA_SOURCE_ROOT}/packages/kova_obs/include" "${KOVA_SOURCE_ROOT}/third_party/yyjson")
target_link_libraries(kova_android PRIVATE android)

# The semantic bridge uses the canonical native agent engine and ICU. An
# embedding engine can also link kova_ui_host_android with its own ICU.
if(KOVA_ANDROID_ICU_ROOT)
    set(ICU_ROOT "${KOVA_ANDROID_ICU_ROOT}/${ANDROID_ABI}")
    list(PREPEND CMAKE_FIND_ROOT_PATH "${ICU_ROOT}")
    set(kova_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
    set(CMAKE_FIND_LIBRARY_SUFFIXES .a)
    find_package(ICU REQUIRED COMPONENTS i18n uc data)
    set(CMAKE_FIND_LIBRARY_SUFFIXES "${kova_library_suffixes}")
    target_sources(kova_android PRIVATE
        "${KOVA_SOURCE_ROOT}/src/ui_host/android/android_agent.cpp"
        "${KOVA_SOURCE_ROOT}/src/ui/agent_bridge.cpp"
        "${KOVA_SOURCE_ROOT}/packages/kova_obs/src/agent_stream.cpp"
        "${KOVA_SOURCE_ROOT}/third_party/yyjson/yyjson.c"
        "${KOVA_SOURCE_ROOT}/src/view_backend/agent_schema.cpp"
        "${KOVA_SOURCE_ROOT}/src/view_backend/view_hir.cpp"
        "${KOVA_SOURCE_ROOT}/src/view_backend/kview_wire.cpp"
        "${KOVA_SOURCE_ROOT}/src/view_backend/kview_verifier.cpp")
    target_link_libraries(kova_android PRIVATE ICU::i18n ICU::uc ICU::data)
endif()
