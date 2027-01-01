# Editor の試聴に GameSession や Script の実行系をリンクせず、発音時刻の評価だけを共有する
add_library(Cue.EffectAudio STATIC Private/EffectAudio.cpp)
target_include_directories(Cue.EffectAudio PUBLIC Public)
target_link_libraries(Cue.EffectAudio PUBLIC Cue.Foundation Cue.Assets Cue.SceneRuntime)
target_compile_features(Cue.EffectAudio PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(Cue.EffectAudio PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()

# Play / 製品の実行 World と配布設定は Platform Host より下位に置く
add_library(Cue.GameRuntime STATIC Private/GameAnimation.cpp Private/GameNavigation.cpp Private/GameSession.cpp Private/GameStartup.cpp Private/SceneStreaming.cpp
    Private/SaveSlots.cpp Private/InputProfiles.cpp)
target_sources(Cue.GameRuntime PRIVATE Private/GameAudio.cpp Private/GameTimelines.cpp Private/TimelinePlayback.cpp)
target_sources(Cue.GameRuntime PRIVATE Private/GameEffects.cpp Private/GameVisuals.cpp Private/GamePools.cpp)
target_include_directories(Cue.GameRuntime PUBLIC Public)
target_link_libraries(Cue.GameRuntime
    PUBLIC Cue.Assets Cue.Foundation Cue.Math Cue.Runtime Cue.Scene Cue.Script Cue.ScriptRuntime Cue.RenderData
        Cue.Audio Cue.Platform
    PRIVATE Cue.CpuMemory Cue.Navigation Cue.SceneRuntime Cue.Animation Cue.EffectAudio Cue.Jobs Cue.Physics Cue.Project
        Cue.Profiler Cue.Profiler.Zones
)
target_compile_features(Cue.GameRuntime PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(Cue.GameRuntime PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
