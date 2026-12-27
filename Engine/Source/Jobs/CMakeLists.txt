# 作業の依存と Thread の再利用を所有し、OS の実装は Host から受け取る
add_library(Cue.Jobs STATIC Private/JobSystem.cpp)
target_include_directories(Cue.Jobs PUBLIC Public)
target_link_libraries(Cue.Jobs PUBLIC Cue.Foundation Cue.Platform PRIVATE Cue.CpuMemory)
target_compile_features(Cue.Jobs PUBLIC cxx_std_20)

if(MSVC)
    target_compile_options(Cue.Jobs PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
