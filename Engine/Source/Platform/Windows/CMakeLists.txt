# 公開契約の Windows 実装と診断出力を一つの Target にまとめる
add_library(Cue.Platform.Windows STATIC
    Private/Diagnostics.cpp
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

target_link_libraries(Cue.Platform.Windows PUBLIC
    Cue.Platform
)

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

# 緊急出力は Debug / Development で有効にし、通常の出力は Host の Sink 設定に従う
target_compile_definitions(Cue.Platform.Windows PRIVATE
    $<$<OR:$<CONFIG:Debug>,$<CONFIG:Development>>:CUE_DEBUG_OUTPUT=1>
    $<$<CONFIG:Release>:CUE_SHIPPING=1>
)

# Window Message と Controller の Native API は Windows 実装からだけ利用する
target_link_libraries(Cue.Platform.Windows PRIVATE user32 shell32 ole32 Xinput9_1_0)
