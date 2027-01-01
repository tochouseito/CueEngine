# 保存用 Scene の正本は Runtime の Entity / GPU Resource と分離する
add_library(Cue.Scene STATIC Private/Scene.cpp Private/AnimationControllerFormat.cpp Private/Timeline.cpp
    Private/PrefabLink.cpp Private/PrefabMerge.cpp Private/NestedPrefab.cpp)
target_include_directories(Cue.Scene PUBLIC Public)
target_link_libraries(Cue.Scene
    PUBLIC Cue.Foundation Cue.Math Cue.Assets Cue.RenderData Cue.ScriptData Cue.Navigation.Data
    PRIVATE Cue.Platform
)
target_compile_features(Cue.Scene PUBLIC cxx_std_20)
target_link_libraries(Cue.Scene PUBLIC Cue.Audio)
if(MSVC)
    target_compile_options(Cue.Scene PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
