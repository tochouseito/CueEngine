# 製品 Project は SDK 同梱分を使い、vcpkg Toolchain を起動せずに依存を解決する
set(cue_audio_packages "${PROJECT_SOURCE_DIR}/ThirdParty/vcpkg_installed/x64-windows/share")
find_package(Ogg CONFIG REQUIRED GLOBAL HINTS "${cue_audio_packages}/ogg")
find_package(Vorbis CONFIG REQUIRED GLOBAL HINTS "${cue_audio_packages}/Vorbis")
unset(cue_audio_packages)
foreach(cue_audio_dependency Ogg::ogg Vorbis::vorbis Vorbis::vorbisfile)
    set_property(TARGET ${cue_audio_dependency} PROPERTY MAP_IMPORTED_CONFIG_DEVELOPMENT Release)
endforeach()
unset(cue_audio_dependency)

add_library(Cue.Audio.Windows STATIC
    Private/AudioDecode.cpp
    Private/WindowsAudioSystem.cpp
)
target_include_directories(Cue.Audio.Windows PUBLIC Public)
target_link_libraries(Cue.Audio.Windows PUBLIC Cue.Audio Cue.Assets)
target_link_libraries(Cue.Audio.Windows PRIVATE Cue.Foundation.Windows Vorbis::vorbisfile xaudio2 ole32)
target_compile_features(Cue.Audio.Windows PUBLIC cxx_std_20)
target_compile_definitions(Cue.Audio.Windows PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
    target_compile_options(Cue.Audio.Windows PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
