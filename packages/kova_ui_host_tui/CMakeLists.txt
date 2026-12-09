add_library(kova_ui_host_tui STATIC src/tui_host.cpp)
add_library(kova::ui_host_tui ALIAS kova_ui_host_tui)
target_include_directories(kova_ui_host_tui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(kova_ui_host_tui PUBLIC kova_ui kova_ui_host_core PRIVATE ICU::uc ICU::i18n Threads::Threads)
