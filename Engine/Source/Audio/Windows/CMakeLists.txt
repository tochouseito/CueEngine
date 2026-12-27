add_library(Cue.Audio.Windows STATIC
    Private/WindowsAudioSystem.cpp
    Private/SpatialAudio.cpp
)
target_include_directories(Cue.Audio.Windows PUBLIC Public)
target_link_libraries(Cue.Audio.Windows PUBLIC Cue.Audio Cue.Assets)
target_link_libraries(Cue.Audio.Windows PRIVATE Cue.Foundation.Windows xaudio2 ole32)
target_compile_features(Cue.Audio.Windows PUBLIC cxx_std_20)
target_compile_definitions(Cue.Audio.Windows PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
    target_compile_options(Cue.Audio.Windows PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
