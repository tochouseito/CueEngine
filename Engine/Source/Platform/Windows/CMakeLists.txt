# 公開契約の Windows 実装と Debugger 用 Log Sink をまとめる
add_library(Cue.Platform.Windows STATIC
    Private/WindowsPlatform.cpp
    Private/WindowsGameInput.cpp
    Private/WindowsThreadServices.cpp
    Private/WindowsEnvironment.cpp
    Private/WindowsFileSystem.cpp
    Private/WindowsAsyncFile.cpp
    Private/WindowsDebugLogSink.cpp
)

target_include_directories(Cue.Platform.Windows PUBLIC
    Public
)

target_link_libraries(Cue.Platform.Windows PUBLIC Cue.Foundation Cue.Platform PRIVATE Cue.Memory)

target_link_libraries(Cue.Platform.Windows PRIVATE
    Cue.Foundation.Windows
)

target_compile_features(Cue.Platform.Windows PUBLIC cxx_std_20)

if(MSVC)
    target_compile_options(Cue.Platform.Windows PRIVATE
        /utf-8
        $<$<CONFIG:Development>:/O2>
        $<$<CONFIG:Development>:/Zi>
    )
endif()

# Release 用の Windows 実装を選択する
target_compile_definitions(Cue.Platform.Windows PRIVATE
    $<$<CONFIG:Release>:CUE_SHIPPING=1>
)

# Window Message と Controller の Native API は Windows 実装からだけ利用する
target_link_libraries(Cue.Platform.Windows PRIVATE user32 shell32 ole32 Xinput9_1_0)
