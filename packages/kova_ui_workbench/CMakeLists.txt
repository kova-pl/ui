add_library(kova_ui_workbench STATIC
    src/data_table.cpp
    src/dock_area.cpp
    src/code_editor.cpp
    src/diff_view.cpp
)
add_library(kova::ui_workbench ALIAS kova_ui_workbench)
target_include_directories(kova_ui_workbench
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(kova_ui_workbench PUBLIC kova_ui PRIVATE ICU::uc)
