cmake_minimum_required(VERSION 3.24)
project(CueRuntime VERSION 0.1.0 LANGUAGES CXX)

# 単体で利用するときも Engine 側の Target・Platform 実装に依存しない
add_library(CueRuntime.Foundation INTERFACE)
target_include_directories(CueRuntime.Foundation INTERFACE Public)
target_compile_features(CueRuntime.Foundation INTERFACE cxx_std_20)
if(MSVC)
    target_compile_options(CueRuntime.Foundation INTERFACE /utf-8)
endif()
add_subdirectory(Memory)

if(PROJECT_IS_TOP_LEVEL)
    enable_testing()
    add_executable(CueRuntimeTests Tests/RuntimeTests.cpp)
    target_link_libraries(CueRuntimeTests PRIVATE Cue.Memory)
    add_test(NAME CueRuntime.Standalone COMMAND CueRuntimeTests)
endif()
