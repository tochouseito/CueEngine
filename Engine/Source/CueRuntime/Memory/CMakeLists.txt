# CPU 確保と所有型を OS の具体実装から独立させる
add_library(Cue.Memory STATIC
    Private/MemoryAllocator.cpp
    Private/MemoryBudget.cpp
    Private/PagePool.cpp
)
target_include_directories(Cue.Memory PUBLIC Public)
target_link_libraries(Cue.Memory PUBLIC CueRuntime.Foundation)
target_compile_features(Cue.Memory PUBLIC cxx_std_20)

# 集計の有無は実装に閉じ、利用側には同じ memory_activity() を提供する
if(CUE_ENABLE_MEMORY_ACTIVITY)
    target_compile_definitions(Cue.Memory PRIVATE "$<$<CONFIG:Debug,Development>:CUE_ENABLE_MEMORY_ACTIVITY=1>")
endif()

if(MSVC)
    target_compile_options(Cue.Memory PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
