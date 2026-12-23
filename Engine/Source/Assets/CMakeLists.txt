find_package(meshoptimizer CONFIG REQUIRED)
set_property(TARGET meshoptimizer::meshoptimizer PROPERTY MAP_IMPORTED_CONFIG_DEVELOPMENT Release)

# CPU 側の Mesh とアセット索引は Native API から独立して扱う
add_library(Cue.Assets STATIC
    Private/AssetCatalog.cpp
    Private/AssetId.cpp
    Private/AssetPack.cpp
    Private/DataTable.cpp
    Private/DiffuseIbl.cpp
    Private/EffectModule.cpp
    Private/EffectGraphHlsl.cpp
    Private/MeshData.cpp
    Private/MeshOptimization.cpp
    Private/ModelAsset.cpp
    Private/PanoramaCubemap.cpp
    Private/ResourceManager.cpp
    Private/ResourceRequests.cpp
    Private/SpecularIbl.cpp
    Private/TextureData.cpp
    Private/VideoClip.cpp
    Private/BuiltinMesh.cpp
)
target_include_directories(Cue.Assets PUBLIC Public)
target_link_libraries(Cue.Assets PUBLIC Cue.Math Cue.Memory Cue.RenderData
    PRIVATE Cue.Jobs Cue.Platform meshoptimizer::meshoptimizer)
target_compile_features(Cue.Assets PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(Cue.Assets PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
