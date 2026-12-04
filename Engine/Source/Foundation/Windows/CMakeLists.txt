# Windows 固有の文字変換・プロセス引数・UUID 生成を Foundation に置く
add_library(Cue.Foundation.Windows STATIC
    Private/CommandLine.cpp
    Private/UtfConversion.cpp
    Private/Uuid.cpp
)

target_include_directories(Cue.Foundation.Windows PUBLIC
    Public
)

target_link_libraries(Cue.Foundation.Windows PUBLIC Cue.Foundation PRIVATE ole32)

target_compile_features(Cue.Foundation.Windows PUBLIC cxx_std_20)

if(MSVC)
    # Development では最適化しても診断用の Symbol を残す
    target_compile_options(Cue.Foundation.Windows PRIVATE
        /utf-8
        $<$<CONFIG:Development>:/O2>
        $<$<CONFIG:Development>:/Zi>
    )
endif()

target_compile_definitions(Cue.Foundation.Windows PRIVATE
    $<$<CONFIG:Release>:CUE_SHIPPING=1>
)
