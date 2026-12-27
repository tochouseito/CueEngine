find_package(meshoptimizer CONFIG REQUIRED)
set_property(TARGET meshoptimizer::meshoptimizer PROPERTY MAP_IMPORTED_CONFIG_DEVELOPMENT Release)

# 製品 Project は SDK 同梱分を使い、vcpkg Toolchain を起動せずに依存を解決する
set(cue_audio_packages "${cueInstalledPackages}/x64-windows/share")
find_package(Ogg CONFIG REQUIRED GLOBAL HINTS "${cue_audio_packages}/ogg")
find_package(Vorbis CONFIG REQUIRED GLOBAL HINTS "${cue_audio_packages}/Vorbis")
unset(cue_audio_packages)
foreach(cue_audio_dependency Ogg::ogg Vorbis::vorbis Vorbis::vorbisfile)
    set_property(TARGET ${cue_audio_dependency} PROPERTY MAP_IMPORTED_CONFIG_DEVELOPMENT Release)
endforeach()
unset(cue_audio_dependency)

# CPU 側の Mesh とアセット索引は Native API から独立して扱う
add_library(Cue.Assets STATIC
    Private/AssetCatalog.cpp
    Private/AssetId.cpp
    Private/AssetPack.cpp
    Private/AudioDecode.cpp
    Private/DataTable.cpp
    Private/DiffuseIbl.cpp
    Private/EffectModule.cpp
    Private/EffectGraphHlsl.cpp
    Private/MaterialGraph.cpp
    Private/MaterialGraphFormat.cpp
    Private/MaterialGraphHlsl.cpp
    Private/MeshData.cpp
    Private/MeshOptimization.cpp
    Private/ModelAsset.cpp
    Private/PanoramaCubemap.cpp
    Private/ResourceManager.cpp
    Private/RetainedResourceCache.cpp
    Private/RetainedResourceCache.h
    Private/ResourceRequests.cpp
    Private/SpecularIbl.cpp
    Private/TextureData.cpp
    Private/VideoClip.cpp
    Private/BuiltinMesh.cpp
)
target_include_directories(Cue.Assets PUBLIC Public)
target_link_libraries(Cue.Assets
    PUBLIC Cue.Foundation Cue.Math Cue.Memory Cue.RenderData
    PRIVATE Cue.CpuMemory Cue.Jobs Cue.Platform meshoptimizer::meshoptimizer Vorbis::vorbisfile
)
target_compile_features(Cue.Assets PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(Cue.Assets PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
