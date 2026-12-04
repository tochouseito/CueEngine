# World と Native C++ Behaviour を組み合わせるサンプルを、通常の検証からも実行する
add_executable(CueEcsCompositionSample Main.cpp)
target_link_libraries(CueEcsCompositionSample PRIVATE Cue.ScriptRuntime)
if(MSVC)
    target_compile_options(CueEcsCompositionSample PRIVATE /utf-8)
endif()
add_test(NAME Cue.Sample.EcsComposition COMMAND CueEcsCompositionSample)
