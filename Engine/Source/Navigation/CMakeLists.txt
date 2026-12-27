# Scene と Runtime は設定だけを共有し、検索・群衆・再生成は Editor と実行側だけにリンクする
find_package(recastnavigation CONFIG REQUIRED GLOBAL)
# Development では他の静的依存と同じ Release CRT のライブラリを用いる
foreach(cue_nav_target Recast Detour DetourCrowd DetourTileCache)
    set_property(TARGET RecastNavigation::${cue_nav_target} PROPERTY MAP_IMPORTED_CONFIG_DEVELOPMENT Release)
endforeach()
add_library(Cue.Navigation.Data INTERFACE)
target_include_directories(Cue.Navigation.Data INTERFACE Public)
target_link_libraries(Cue.Navigation.Data INTERFACE Cue.Math Cue.Foundation)
add_library(Cue.Navigation STATIC Private/Navigation.cpp)
target_link_libraries(Cue.Navigation PUBLIC Cue.Navigation.Data
    PRIVATE RecastNavigation::Recast RecastNavigation::Detour RecastNavigation::DetourCrowd RecastNavigation::DetourTileCache)
target_compile_features(Cue.Navigation PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(Cue.Navigation PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
