# CPU 確保と所有型を OS の具体実装から独立させる
add_library(Cue.Memory STATIC
    Private/MemoryAllocator.cpp
    Private/PagePool.cpp
)
target_include_directories(Cue.Memory PUBLIC Public)
target_link_libraries(Cue.Memory PUBLIC Cue.Foundation)
target_compile_features(Cue.Memory PUBLIC cxx_std_20)

if(MSVC)
    target_compile_options(Cue.Memory PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
