# Assimp は OBJ、GLB、FBX を処理する Editor 用 Target に閉じ込め、製品 Runtime へ伝播させない
find_package(assimp 6.0.4 EXACT CONFIG REQUIRED)

add_library(Cue.ModelImport STATIC
    Private/AnimationRetarget.cpp
    Public/ModelImport/AnimationRetarget.h
    Private/ObjImporter.cpp
    Private/GlbSkin.cpp
    Private/GlbSkin.h
    Private/GlbSource.cpp
    Private/GlbSource.h
    Public/ModelImport/GlbImporter.h
    Public/ModelImport/ObjImporter.h
    Public/ModelImport/SceneImporter.h
)
target_include_directories(Cue.ModelImport PUBLIC Public)
target_link_libraries(Cue.ModelImport
    PUBLIC Cue.RenderData Cue.Foundation Cue.Math
    PRIVATE Cue.Assets Cue.Platform assimp::assimp
)
target_compile_features(Cue.ModelImport PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(Cue.ModelImport PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
