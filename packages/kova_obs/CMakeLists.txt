cmake_minimum_required(VERSION 3.20)
project(kova_obs LANGUAGES CXX)

find_package(Threads REQUIRED)

add_library(kova_obs STATIC src/agent_stream.cpp)
add_library(kova::obs ALIAS kova_obs)
target_include_directories(kova_obs PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(kova_obs PUBLIC cxx_std_20)
target_link_libraries(kova_obs PRIVATE Threads::Threads)
set_target_properties(kova_obs PROPERTIES POSITION_INDEPENDENT_CODE ON)
