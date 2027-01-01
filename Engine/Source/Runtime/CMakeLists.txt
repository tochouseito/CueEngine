# Frame 制御は Runtime 本体から独立した契約と実装を持つ
add_subdirectory(Frame)

add_library(Cue.Runtime STATIC
    Private/CameraScreen.cpp
    Private/CameraRailSystem.cpp
    Private/CameraShake.cpp
    Private/ObjectPool.cpp
    Private/ScriptComponent.cpp
    Private/Runtime.cpp
    Private/SplineComponent.cpp
    Private/SplineDistance.cpp
    Private/World.cpp
    Private/WorldHierarchy.cpp
)

target_include_directories(Cue.Runtime PUBLIC
    Public
)

target_link_libraries(Cue.Runtime PUBLIC Cue.Foundation Cue.Runtime.Frame Cue.ECS Cue.Math Cue.Assets Cue.RenderData Cue.Navigation.Data)
# World は既存の JobSystem を借用し、Job の実装を公開 Header に持たない
target_link_libraries(Cue.Runtime PRIVATE Cue.CpuMemory Cue.Jobs Cue.Memory)

# Transform の配置を World・SceneRuntime・利用側で同じ設定に揃える
option(CUE_ENABLE_TRANSFORM_MICRO_ARRAY "Store TransformComponent in MicroArray pages" OFF)
target_compile_definitions(Cue.Runtime PUBLIC "$<$<BOOL:${CUE_ENABLE_TRANSFORM_MICRO_ARRAY}>:CUE_ENABLE_TRANSFORM_MICRO_ARRAY>")

target_compile_features(Cue.Runtime PUBLIC cxx_std_20)
target_link_libraries(Cue.Runtime PUBLIC Cue.Audio Cue.ScriptData)

if(MSVC)
    target_compile_options(Cue.Runtime PRIVATE
        /utf-8
        $<$<CONFIG:Development>:/O2>
        $<$<CONFIG:Development>:/Zi>
    )
endif()
