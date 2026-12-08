# CPU 側の Mesh とアセット索引は Native API から独立して扱う
add_library(Cue.Assets STATIC
    Private/AssetCatalog.cpp
    Private/AssetId.cpp
    Private/AssetPack.cpp
    Private/DataTable.cpp
    Private/MeshData.cpp
    Private/ModelAsset.cpp
    Private/ResourceManager.cpp
    Private/ResourceRequests.cpp
    Private/TextureData.cpp
    Private/BuiltinMesh.cpp
)
target_include_directories(Cue.Assets PUBLIC Public)
target_link_libraries(Cue.Assets PUBLIC Cue.Math Cue.Memory PRIVATE Cue.Jobs Cue.Platform)
target_compile_features(Cue.Assets PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(Cue.Assets PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()
