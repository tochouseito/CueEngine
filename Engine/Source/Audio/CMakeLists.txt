# Audio の契約は GameSession から利用し、デバイス固有の実装は Host が選択する
add_library(Cue.Audio INTERFACE)
target_include_directories(Cue.Audio INTERFACE Public)
target_link_libraries(Cue.Audio INTERFACE Cue.Foundation)
target_compile_features(Cue.Audio INTERFACE cxx_std_20)

if(WIN32)
    add_subdirectory(Windows)
endif()
