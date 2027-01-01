if(MSVC)
    # Test Source の日本語コメントを UTF-8 として扱う
    add_compile_options(/utf-8)
endif()

# Foundation と公開 Header は Platform 実装なしで単独検証する
find_package(Threads REQUIRED)

add_executable(CueMemoryAllocatorTests Memory/MemoryAllocatorTests.cpp)
target_link_libraries(CueMemoryAllocatorTests PRIVATE Cue.Memory Threads::Threads)
# 決定済みの構成で集計の有無を確認する。TracyX へのリンクは不要
if(CUE_ENABLE_MEMORY_ACTIVITY OR TARGET Cue.TracyXClient)
    target_compile_definitions(CueMemoryAllocatorTests PRIVATE
        "$<$<CONFIG:Debug,Development>:CUE_TEST_EXPECT_MEMORY_ACTIVITY=1>")
endif()
add_test(NAME Cue.Memory.Allocator COMMAND CueMemoryAllocatorTests)
set_tests_properties(Cue.Memory.Allocator PROPERTIES TIMEOUT 10)
add_executable(CuePagePoolTests Memory/PagePoolTests.cpp)
target_link_libraries(CuePagePoolTests PRIVATE Cue.Memory Threads::Threads)
add_test(NAME Cue.Memory.PagePool COMMAND CuePagePoolTests)
set_tests_properties(Cue.Memory.PagePool PROPERTIES TIMEOUT 10)

# 複数の所有元、PMR、ページ、実際の World が用途別の予算を共有することを確認する
add_executable(CueCpuBudgetTests Memory/CpuBudgetTests.cpp)
target_link_libraries(CueCpuBudgetTests PRIVATE Cue.CpuMemory Cue.Runtime Threads::Threads)
add_test(NAME Cue.Memory.CpuBudget COMMAND CueCpuBudgetTests)
set_tests_properties(Cue.Memory.CpuBudget PROPERTIES TIMEOUT 30)

# Camera の数値契約と Scene Component を Native API なしで検証する
add_executable(CueProjectionTests Math/ProjectionTests.cpp)
target_link_libraries(CueProjectionTests PRIVATE Cue.Math)
add_test(NAME Cue.Math.Projection COMMAND CueProjectionTests)
add_executable(CueNavigationTests Navigation/NavigationTests.cpp)
target_link_libraries(CueNavigationTests PRIVATE Cue.Navigation)
add_test(NAME Cue.Navigation.Route COMMAND CueNavigationTests)
add_executable(CueSceneNavigationBakeTests Navigation/SceneNavigationBakeTests.cpp)
target_link_libraries(CueSceneNavigationBakeTests PRIVATE Cue.SceneRuntime)
add_test(NAME Cue.Navigation.SceneBake COMMAND CueSceneNavigationBakeTests)
add_executable(CueCameraTests Runtime/CameraTests.cpp)
target_link_libraries(CueCameraTests PRIVATE Cue.Runtime)
add_test(NAME Cue.Runtime.Camera COMMAND CueCameraTests)
# 経路の形状と親子 Transform を描画環境なしで検証する
add_executable(CueSplineTests Runtime/SplineTests.cpp)
target_link_libraries(CueSplineTests PRIVATE Cue.Runtime)
add_test(NAME Cue.Runtime.Spline COMMAND CueSplineTests)
set_tests_properties(Cue.Runtime.Spline PROPERTIES TIMEOUT 10)
add_executable(CueSceneRenderComponentsTests Scene/SceneRenderComponentsTests.cpp)
target_link_libraries(CueSceneRenderComponentsTests PRIVATE Cue.SceneRuntime)
add_test(NAME Cue.Scene.RenderComponents COMMAND CueSceneRenderComponentsTests)
add_executable(CueEffectEditorTests Scene/EffectEditorTests.cpp)
add_executable(CueEffectModuleTests Scene/EffectModuleTests.cpp)
target_link_libraries(CueEffectModuleTests PRIVATE Cue.SceneRuntime)
get_property(taskEffectDxcDirectory GLOBAL PROPERTY CUE_DXC_RUNTIME_DIR)
if(WIN32 AND EXISTS "${taskEffectDxcDirectory}/dxc.exe")
    # 本体と同じ DXC へグラフから生成した式とテスト用の入口を渡す
    add_test(NAME Cue.Effect.Modules COMMAND CueEffectModuleTests "EffectGraph-$<CONFIG>.hlsl" "EffectGraph-$<CONFIG>.lut")
    add_test(NAME Cue.Effect.Modules.Dxc COMMAND "${taskEffectDxcDirectory}/dxc.exe"
        -T cs_6_0 -E main -WX -Ges -Fo "EffectGraph-$<CONFIG>.dxil" "EffectGraph-$<CONFIG>.hlsl")
    set_tests_properties(Cue.Effect.Modules PROPERTIES FIXTURES_SETUP CueEffectGraphSource)
    set_tests_properties(Cue.Effect.Modules.Dxc PROPERTIES FIXTURES_REQUIRED CueEffectGraphSource
        FIXTURES_SETUP CueEffectGraphBytecode)
    add_executable(CueDX12EffectGraphTests Renderer/DX12EffectGraphTests.cpp)
    target_link_libraries(CueDX12EffectGraphTests PRIVATE Cue.Renderer.DX12 Cue.Assets)
    add_test(NAME Cue.Effect.Modules.Warp COMMAND CueDX12EffectGraphTests
        "EffectGraph-$<CONFIG>.dxil" "EffectGraph-$<CONFIG>.lut")
    set_tests_properties(Cue.Effect.Modules.Warp PROPERTIES FIXTURES_REQUIRED CueEffectGraphBytecode TIMEOUT 60)
else()
    add_test(NAME Cue.Effect.Modules COMMAND CueEffectModuleTests)
endif()
add_executable(CueEffectAdvancedTests Scene/EffectAdvancedTests.cpp)
target_link_libraries(CueEffectAdvancedTests PRIVATE Cue.SceneRuntime)
add_test(NAME Cue.Effect.Advanced COMMAND CueEffectAdvancedTests
    "${CMAKE_CURRENT_SOURCE_DIR}/../../Samples/RotateCube/Content/Effects/SparkArc.cuefx")
target_link_libraries(CueEffectEditorTests PRIVATE Cue.SceneRuntime)
add_test(NAME Cue.Effect.Editor COMMAND CueEffectEditorTests
    "${CMAKE_CURRENT_SOURCE_DIR}/../../Samples/RotateCube/Content/Effects/ArcBeam.cuefx")

add_executable(CuePanoramaCubemapTests Assets/PanoramaCubemapTests.cpp)
target_link_libraries(CuePanoramaCubemapTests PRIVATE Cue.Assets)
add_test(NAME Cue.Assets.PanoramaCubemap COMMAND CuePanoramaCubemapTests)
add_executable(CueRenderSceneTests Renderer/RenderSceneTests.cpp)
target_link_libraries(CueRenderSceneTests PRIVATE Cue.SceneRuntime Cue.Renderer.SceneRender Threads::Threads)
add_test(NAME Cue.Renderer.SceneExtraction COMMAND CueRenderSceneTests)
foreach(taskSceneRenderHeader RenderData/RenderScene SceneRender/SceneRenderer SceneRuntime/RenderSceneExtraction)
    set(taskSceneRenderHeaderSource "${CMAKE_CURRENT_BINARY_DIR}/SceneRenderHeaders/${taskSceneRenderHeader}.cpp")
    file(GENERATE OUTPUT "${taskSceneRenderHeaderSource}" CONTENT "#include <${taskSceneRenderHeader}.h>\n")
    target_sources(CueRenderSceneTests PRIVATE "${taskSceneRenderHeaderSource}")
endforeach()

# CPU Geometry と Cube は Platform / Renderer なしで検証する
add_executable(CueMeshDataTests Assets/MeshDataTests.cpp)
target_link_libraries(CueMeshDataTests PRIVATE Cue.Assets)
add_test(NAME Cue.Assets.MeshData COMMAND CueMeshDataTests)
add_executable(CueMaterialGraphTests Assets/MaterialGraphTests.cpp)
target_link_libraries(CueMaterialGraphTests PRIVATE Cue.Assets)
if(WIN32 AND EXISTS "${taskEffectDxcDirectory}/dxc.exe")
    add_test(NAME Cue.Assets.MaterialGraph COMMAND CueMaterialGraphTests "MaterialGraph-$<CONFIG>.hlsl")
    add_test(NAME Cue.Assets.MaterialGraph.Dxc COMMAND "${taskEffectDxcDirectory}/dxc.exe"
        -T ps_6_0 -E ps_main -WX -Ges -Fo "MaterialGraph-$<CONFIG>.dxil" "MaterialGraph-$<CONFIG>.hlsl")
    set_tests_properties(Cue.Assets.MaterialGraph PROPERTIES FIXTURES_SETUP CueMaterialGraphSource)
    set_tests_properties(Cue.Assets.MaterialGraph.Dxc PROPERTIES FIXTURES_REQUIRED CueMaterialGraphSource)
    add_test(NAME Cue.Assets.MaterialGraph.Cook COMMAND "${CMAKE_COMMAND}"
        "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DCUE_FIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/MaterialPack/$<CONFIG>"
        "-DCUE_ASSET_COOKER=$<TARGET_FILE:CueAssetCooker>"
        "-DCUE_GRAPH_TEST=$<TARGET_FILE:CueMaterialGraphTests>"
        "-DCUE_DXC=${taskEffectDxcDirectory}/dxc.exe"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/Assets/MaterialGraphCookTests.cmake")
    set_tests_properties(Cue.Assets.MaterialGraph.Cook PROPERTIES TIMEOUT 60)
else()
    add_test(NAME Cue.Assets.MaterialGraph COMMAND CueMaterialGraphTests)
endif()

# 既存の meshoptimizer で Cache と Overdraw の参考値を出し、実機試験の GPU 実測と区別する
find_package(meshoptimizer CONFIG REQUIRED)
set_property(TARGET meshoptimizer::meshoptimizer PROPERTY MAP_IMPORTED_CONFIG_DEVELOPMENT Release)
add_executable(CueMeshOrderTests Assets/MeshOrderTests.cpp)
target_link_libraries(CueMeshOrderTests PRIVATE Cue.Assets meshoptimizer::meshoptimizer)
add_test(NAME Cue.Assets.MeshOrder COMMAND CueMeshOrderTests)
add_executable(CueMeshHeaderCompile Assets/PublicHeaderCompile.cpp)
target_link_libraries(CueMeshHeaderCompile PRIVATE Cue.Assets)
add_test(NAME Cue.Assets.PublicHeaders COMMAND CueMeshHeaderCompile)
foreach(taskAssetHeader AssetCatalog AssetId AssetPack AudioClip AudioDecode MaterialGraph MeshData BuiltinMesh
                        ResourceManager TextureData)
    set(taskAssetHeaderSource "${CMAKE_CURRENT_BINARY_DIR}/AssetHeaders/${taskAssetHeader}.cpp")
    file(GENERATE OUTPUT "${taskAssetHeaderSource}" CONTENT "#include <Assets/${taskAssetHeader}.h>\n")
    target_sources(CueMeshHeaderCompile PRIVATE "${taskAssetHeaderSource}")
endforeach()

add_executable(CueResourceManagerTests Assets/ResourceManagerTests.cpp)
target_link_libraries(CueResourceManagerTests PRIVATE Cue.Assets Cue.Platform Cue.CpuMemory Threads::Threads)
add_test(NAME Cue.Assets.ResourceManager COMMAND CueResourceManagerTests)
set_tests_properties(Cue.Assets.ResourceManager PROPERTIES TIMEOUT 15)

if(WIN32)
    add_executable(CueAssetCatalogTests Assets/AssetCatalogTests.cpp)
    target_link_libraries(CueAssetCatalogTests PRIVATE Cue.Assets Cue.Memory Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Assets.Catalog COMMAND CueAssetCatalogTests)
endif()

if(TARGET Cue.ModelImport)
    add_executable(CueObjImporterTests Assets/ObjImporterTests.cpp)
    target_link_libraries(CueObjImporterTests PRIVATE Cue.ModelImport Cue.Assets
        Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Assets.ObjImporter COMMAND CueObjImporterTests)

    add_executable(CueGlbImporterTests Assets/GlbImporterTests.cpp)
    target_link_libraries(CueGlbImporterTests PRIVATE Cue.ModelImport Cue.Assets
        Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Assets.GlbImporter COMMAND CueGlbImporterTests)

    add_executable(CueSkeletalAnimationTests Assets/SkeletalAnimationTests.cpp)
    target_link_libraries(CueSkeletalAnimationTests PRIVATE Cue.Animation Cue.ModelImport Cue.Assets Cue.Scene
        Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Animation.Sampling COMMAND CueSkeletalAnimationTests)
endif()

# Scene 定義は Runtime 非依存、実体化は別の接続 Target で検証する
add_executable(CueSceneTests Scene/SceneTests.cpp)
target_link_libraries(CueSceneTests PRIVATE Cue.Scene)
add_test(NAME Cue.Scene.Core COMMAND CueSceneTests)
add_executable(CueSceneHeaderCompile Scene/PublicHeaderCompile.cpp)
target_link_libraries(CueSceneHeaderCompile PRIVATE Cue.Scene)
add_test(NAME Cue.Scene.PublicHeaders COMMAND CueSceneHeaderCompile)
add_executable(CueSceneInstantiationTests Scene/SceneInstantiationTests.cpp)
target_link_libraries(CueSceneInstantiationTests PRIVATE Cue.SceneRuntime Threads::Threads)
add_test(NAME Cue.Scene.Instantiation COMMAND CueSceneInstantiationTests)
add_executable(CueTimelinePlayerTests Scene/TimelinePlayerTests.cpp)
target_link_libraries(CueTimelinePlayerTests PRIVATE Cue.SceneRuntime)
add_test(NAME Cue.Scene.TimelinePlayer COMMAND CueTimelinePlayerTests)
add_executable(CueSceneCapacityTests Scene/SceneCapacityTests.cpp)
target_link_libraries(CueSceneCapacityTests PRIVATE Cue.SceneRuntime)
add_test(NAME Cue.Scene.InstantiationCapacity COMMAND CueSceneCapacityTests)
add_executable(CuePrefabTests Scene/PrefabTests.cpp)
target_link_libraries(CuePrefabTests PRIVATE Cue.SceneRuntime)
add_test(NAME Cue.Scene.Prefab COMMAND CuePrefabTests)
add_executable(CueObjectPoolTests Scene/ObjectPoolTests.cpp)
target_link_libraries(CueObjectPoolTests PRIVATE Cue.SceneRuntime Threads::Threads)
add_test(NAME Cue.Scene.ObjectPool COMMAND CueObjectPoolTests)
if(WIN32)
    # 製品用 Cooker と Runtime の位置指定読込を同じ Pack で確認する
    target_link_libraries(CuePrefabTests PRIVATE Cue.WindowsHost Cue.Physics Cue.Memory Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Scene.PrefabPack COMMAND "${CMAKE_COMMAND}"
        "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DCUE_ASSET_COOKER=$<TARGET_FILE:CueAssetCooker>"
        "-DCUE_FIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/PrefabPack/$<CONFIG>"
        "-DCUE_TEST_EXE=$<TARGET_FILE:CuePrefabTests>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/Scene/PrefabPackTests.cmake")
    set_tests_properties(Cue.Scene.PrefabPack PROPERTIES TIMEOUT 60)
    # Nested Prefab の解決順、Play と製品の一致、循環・欠落時の Pack 保全を別の Fixture で調べる
    add_test(NAME Cue.Scene.NestedPrefabPack COMMAND "${CMAKE_COMMAND}"
        "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DCUE_ASSET_COOKER=$<TARGET_FILE:CueAssetCooker>"
        "-DCUE_FIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/NestedPrefabPack/$<CONFIG>"
        "-DCUE_TEST_EXE=$<TARGET_FILE:CuePrefabTests>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/Scene/NestedPrefabPackTests.cmake")
    set_tests_properties(Cue.Scene.NestedPrefabPack PROPERTIES TIMEOUT 60)
    # Scene の Timeline だけが参照する素材の収録と、壊れた入力での旧 Pack 保全を確認する
    add_test(NAME Cue.Scene.TimelinePack COMMAND "${CMAKE_COMMAND}"
        "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DCUE_ASSET_COOKER=$<TARGET_FILE:CueAssetCooker>"
        "-DCUE_FIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/TimelinePack/$<CONFIG>"
        "-DCUE_TEST_EXE=$<TARGET_FILE:CuePrefabTests>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/Scene/TimelinePackTests.cmake")
    set_tests_properties(Cue.Scene.TimelinePack PROPERTIES TIMEOUT 60)
    add_test(NAME Cue.Assets.PackagePlan COMMAND "${CMAKE_COMMAND}"
        "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DCUE_ASSET_COOKER=$<TARGET_FILE:CueAssetCooker>"
        "-DCUE_FIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/PackagePlan/$<CONFIG>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/Assets/AssetPackagePlanTests.cmake")
    set_tests_properties(Cue.Assets.PackagePlan PROPERTIES TIMEOUT 120)
endif()

# World の Instance・Handle・System・Transform を Window / GPU なしで検証する
add_executable(CueWorldTests Runtime/WorldTests.cpp)
target_link_libraries(CueWorldTests PRIVATE Cue.Runtime Threads::Threads)
add_test(NAME Cue.Runtime.World COMMAND CueWorldTests)

add_executable(CuePhysicsTests Runtime/PhysicsTests.cpp)
target_link_libraries(CuePhysicsTests PRIVATE Cue.Physics Cue.SceneRuntime)
add_test(NAME Cue.Runtime.Physics COMMAND CuePhysicsTests)
set_tests_properties(Cue.Runtime.World PROPERTIES TIMEOUT 20)
add_executable(CueWorldHeaderCompile Runtime/WorldHeaderCompile.cpp)
target_link_libraries(CueWorldHeaderCompile PRIVATE Cue.Runtime)
add_test(NAME Cue.Runtime.WorldPublicHeaders COMMAND CueWorldHeaderCompile)
add_executable(CueWorldComponentCapacityTests Runtime/WorldComponentCapacityTests.cpp)
target_link_libraries(CueWorldComponentCapacityTests PRIVATE Cue.Runtime)
add_test(NAME Cue.Runtime.WorldComponentCapacity COMMAND CueWorldComponentCapacityTests)

# 数学型と各 Header は Native Backend なしで検証する
add_executable(CueMathTests Math/MathTests.cpp)
target_link_libraries(CueMathTests PRIVATE Cue.Math)
add_test(NAME Cue.Math.Core COMMAND CueMathTests)

add_executable(CueMathHeaderCompile Math/PublicHeaderCompile.cpp)
target_link_libraries(CueMathHeaderCompile PRIVATE Cue.Math)
add_test(NAME Cue.Math.PublicHeaders COMMAND CueMathHeaderCompile)
# 各公開 Header を別の翻訳単位にし、Include 順の偶然による不足を検出する
add_executable(CueCurveTests Math/CurveTests.cpp)
target_link_libraries(CueCurveTests PRIVATE Cue.Math)
add_test(NAME Cue.Math.Curves COMMAND CueCurveTests)

foreach(taskMathHeader Curves Scalar VectorOperations Vector2 Vector3 Vector4 Quaternion Matrix4x4 Transform Projection Math)
    set(taskMathHeaderSource "${CMAKE_CURRENT_BINARY_DIR}/MathHeaders/${taskMathHeader}.cpp")
    file(GENERATE OUTPUT "${taskMathHeaderSource}" CONTENT "#include <Math/${taskMathHeader}.h>\n")
    target_sources(CueMathHeaderCompile PRIVATE "${taskMathHeaderSource}")
endforeach()

# 旧 ECS の Entity / Pool / Pipeline / Prototype を Native Backend なしで検証する
add_executable(CueECSHeaderCompile ECS/PublicHeaderCompile.cpp)
target_link_libraries(CueECSHeaderCompile PRIVATE Cue.ECS)
add_test(NAME Cue.ECS.PublicHeaders COMMAND CueECSHeaderCompile)
add_executable(CueECSTests ECS/ECSTests.cpp ECS/RegistryPeer.cpp ECS/RegressionTests.cpp)
target_link_libraries(CueECSTests PRIVATE Cue.ECS Threads::Threads)
add_test(NAME Cue.ECS.LegacyParity COMMAND CueECSTests)
set_tests_properties(Cue.ECS.LegacyParity PROPERTIES TIMEOUT 15)

add_executable(CueMicroArrayTests ECS/MicroArrayTests.cpp)
target_link_libraries(CueMicroArrayTests PRIVATE Cue.Runtime Cue.Memory)
add_test(NAME Cue.ECS.MicroArray COMMAND CueMicroArrayTests)

add_executable(CueTimingTraceTests Foundation/TimingTraceTests.cpp)
target_link_libraries(CueTimingTraceTests PRIVATE Cue.Profiler Threads::Threads)
add_test(NAME Cue.Foundation.TimingTrace COMMAND CueTimingTraceTests)

add_executable(CueSpikeTriggerTests Performance/SpikeTriggerTests.cpp)
target_link_libraries(CueSpikeTriggerTests PRIVATE Cue.Profiler Threads::Threads)
add_test(NAME Cue.Performance.SpikeTrigger COMMAND CueSpikeTriggerTests)

add_executable(CueFoundationResultTests Foundation/ResultTests.cpp)
target_link_libraries(CueFoundationResultTests PRIVATE Cue.Foundation)
add_test(NAME Cue.Foundation.Result COMMAND CueFoundationResultTests)

add_executable(CueStringIdTests Foundation/StringIdTests.cpp)
target_link_libraries(CueStringIdTests PRIVATE Cue.Foundation)
add_test(NAME Cue.Foundation.StringId COMMAND CueStringIdTests)

add_executable(CueRandomTests Foundation/RandomTests.cpp)
target_link_libraries(CueRandomTests PRIVATE Cue.Foundation)
add_test(NAME Cue.Foundation.Random COMMAND CueRandomTests)

add_executable(CueFoundationPathTests Foundation/PathTests.cpp)
target_link_libraries(CueFoundationPathTests PRIVATE Cue.Foundation)
add_test(NAME Cue.Foundation.Path COMMAND CueFoundationPathTests)

# Project の公開契約は Win32 / Editor / Renderer なしで Compile する
add_executable(CueProjectHeaderCompile Project/PublicHeaderCompile.cpp)
target_link_libraries(CueProjectHeaderCompile PRIVATE Cue.Project)
add_test(NAME Cue.Project.PublicHeaders COMMAND CueProjectHeaderCompile)

# 計測分布の p95、固定容量、Overflow と入れ子 Guard を確認する
add_executable(CueFoundationTimingTests Foundation/TimingSamplesTests.cpp)
target_link_libraries(CueFoundationTimingTests PRIVATE Cue.Profiler)
add_test(NAME Cue.Foundation.TimingSamples COMMAND CueFoundationTimingTests)

# 共通 Profiler の全標本集計、終了後保持、並行記録、容量超過と循環履歴を検証する
add_executable(CueProfilerTests Profiler/ProfilerTests.cpp)
target_link_libraries(CueProfilerTests PRIVATE Cue.Profiler Threads::Threads)
add_test(NAME Cue.Profiler.Core COMMAND CueProfilerTests)

# Windows 調査 Tool の File 出力を、Platform 非依存の Profiler 本体から分離して検証する
if(WIN32)
    add_executable(CueSpikeTraceExportTests Performance/SpikeTraceExportTests.cpp)
    target_link_libraries(CueSpikeTraceExportTests PRIVATE Cue.Profiler Threads::Threads)
    add_test(NAME Cue.Profiler.TraceExport COMMAND CueSpikeTraceExportTests)
endif()

add_executable(CueLoggingHeaderCompile Logging/PublicHeaderCompile.cpp)
target_link_libraries(CueLoggingHeaderCompile PRIVATE Cue.Logging)
add_test(NAME Cue.Logging.PublicHeaders COMMAND CueLoggingHeaderCompile)

if(WIN32)
    add_executable(CueSceneFileTests Scene/SceneFileTests.cpp)
    add_executable(CueDX12DepthTests Renderer/DX12DepthTests.cpp)
    target_link_libraries(CueDX12DepthTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.Depth COMMAND CueDX12DepthTests)
    set_tests_properties(Cue.Renderer.DX12.Depth PROPERTIES TIMEOUT 20)
    add_executable(CueDX12SceneRendererTests Renderer/DX12SceneRendererTests.cpp)
    target_include_directories(CueDX12SceneRendererTests PRIVATE ../Source/Renderer/DX12/Private)
    target_link_libraries(CueDX12SceneRendererTests PRIVATE Cue.Renderer.DX12 Cue.ScriptPlay Cue.Jobs Cue.Memory Cue.Platform.Windows
                                                               Cue.Foundation.Windows Cue.WindowsHost Cue.Project Cue.SceneRuntime)
    add_test(NAME Cue.Renderer.DX12.SceneRenderer COMMAND CueDX12SceneRendererTests)
    add_test(NAME Cue.Renderer.DX12.ScriptTexture COMMAND CueDX12SceneRendererTests --script-texture)
    add_test(NAME Cue.Renderer.DX12.SpotLight COMMAND CueDX12SceneRendererTests --spotlight)
    add_test(NAME Cue.Renderer.DX12.PointLightShadow COMMAND CueDX12SceneRendererTests --point-shadow)
    add_test(NAME Cue.Renderer.DX12.DiffuseModels COMMAND CueDX12SceneRendererTests --diffuse-models)
    add_test(NAME Cue.Renderer.DX12.AlphaMask COMMAND CueDX12SceneRendererTests --alpha-mask)
    add_test(NAME Cue.Renderer.DX12.TriangleOrder COMMAND CueDX12SceneRendererTests --triangle-order)
    add_test(NAME Cue.Renderer.DX12.GpuOcclusionCells COMMAND CueDX12SceneRendererTests --gpu-cells)
    add_test(NAME Cue.Renderer.DX12.EffectParticles COMMAND CueDX12SceneRendererTests --particles)
    add_test(NAME Cue.Renderer.DX12.PostProcess COMMAND CueDX12SceneRendererTests --post)
    add_test(NAME Cue.Renderer.DX12.Picking COMMAND CueDX12SceneRendererTests --pick)
    add_test(NAME Cue.Renderer.DX12.Vignette COMMAND CueDX12SceneRendererTests --vignette)
    add_test(NAME Cue.Renderer.DX12.ShadingRate COMMAND CueDX12SceneRendererTests --vrs)
    add_test(NAME Cue.Renderer.DX12.DebugViews COMMAND CueDX12SceneRendererTests --debug-views)
    add_test(NAME Cue.Renderer.DX12.FilterViews COMMAND CueDX12SceneRendererTests --filter-views)
    add_test(NAME Cue.Renderer.DX12.FilterModern COMMAND CueDX12SceneRendererTests --filter-modern)
    add_test(NAME Cue.Renderer.DX12.FilterMesh COMMAND CueDX12SceneRendererTests --filter-mesh)
    set_tests_properties(Cue.Renderer.DX12.FilterMesh Cue.Renderer.DX12.FilterModern
        PROPERTIES TIMEOUT 240 SKIP_REGULAR_EXPRESSION "Filter path unsupported on this adapter")
    add_test(NAME Cue.Renderer.DX12.SkeletalAnimation COMMAND CueDX12SceneRendererTests --skeletal-animation)
    add_test(NAME Cue.Renderer.DX12.Skybox COMMAND CueDX12SceneRendererTests --skybox)
    # WARP で Shader と複数 View の Pipeline を初回生成する時間も含める。
    set_tests_properties(Cue.Renderer.DX12.DebugViews Cue.Renderer.DX12.FilterViews Cue.Renderer.DX12.ShadingRate
        Cue.Renderer.DX12.SceneRenderer Cue.Renderer.DX12.ScriptTexture Cue.Renderer.DX12.SpotLight
        Cue.Renderer.DX12.PointLightShadow Cue.Renderer.DX12.DiffuseModels Cue.Renderer.DX12.AlphaMask
        Cue.Renderer.DX12.TriangleOrder
        Cue.Renderer.DX12.GpuOcclusionCells Cue.Renderer.DX12.EffectParticles Cue.Renderer.DX12.Vignette Cue.Renderer.DX12.PostProcess
        Cue.Renderer.DX12.SkeletalAnimation Cue.Renderer.DX12.Skybox Cue.Renderer.DX12.Picking PROPERTIES TIMEOUT 240)
    add_executable(CueDX12SceneHiZTests Renderer/DX12SceneHiZTests.cpp)
    target_include_directories(CueDX12SceneHiZTests PRIVATE ../Source/Renderer/DX12/Private)
    target_link_libraries(CueDX12SceneHiZTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.SceneHiZ COMMAND CueDX12SceneHiZTests)
    # Copy Queue の実転送・Page 共有・Fence と借用に基づく遅延破棄を WARP で検証する
    add_executable(CueDX12MeshPoolTests Renderer/DX12MeshPoolTests.cpp)
    target_link_libraries(CueDX12MeshPoolTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.MeshPool COMMAND CueDX12MeshPoolTests)
    set_tests_properties(Cue.Renderer.DX12.MeshPool PROPERTIES TIMEOUT 30)
    foreach(taskMeshHeader RHI/MeshPool DX12/DX12MeshPool)
        string(REPLACE "/" "_" taskMeshHeaderName "${taskMeshHeader}")
        set(taskMeshHeaderSource "${CMAKE_CURRENT_BINARY_DIR}/MeshHeaders/${taskMeshHeaderName}.cpp")
        file(GENERATE OUTPUT "${taskMeshHeaderSource}" CONTENT "#include <${taskMeshHeader}.h>\n")
        target_sources(CueDX12MeshPoolTests PRIVATE "${taskMeshHeaderSource}")
    endforeach()
    target_link_libraries(CueSceneFileTests PRIVATE Cue.Scene Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Scene.FileLoading COMMAND CueSceneFileTests)
    add_executable(CueInputLatencyTests Editor/InputLatencyTests.cpp)
    target_link_libraries(CueInputLatencyTests PRIVATE Cue.EditorHost Cue.Platform.Windows Cue.Foundation.Windows imgui::imgui)
    add_test(NAME Cue.Editor.InputLatency COMMAND CueInputLatencyTests)
    set_tests_properties(Cue.Editor.InputLatency PROPERTIES TIMEOUT 45)

    add_executable(CueLoggerTests Logging/LoggerTests.cpp)
    target_link_libraries(CueLoggerTests PRIVATE Cue.Logging Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Logging.Logger COMMAND CueLoggerTests)
    set_tests_properties(Cue.Logging.Logger PROPERTIES TIMEOUT 15)
    add_executable(CueDiagnosticRoutingTests Logging/DiagnosticRoutingTests.cpp)
    target_link_libraries(CueDiagnosticRoutingTests PRIVATE Cue.Logging Cue.Diagnostics)
    add_test(NAME Cue.Logging.DiagnosticRouting COMMAND CueDiagnosticRoutingTests)
    set_tests_properties(Cue.Logging.DiagnosticRouting PROPERTIES TIMEOUT 15)
    add_executable(CueHostLoggingTests Logging/HostLoggingTests.cpp)
    target_link_libraries(CueHostLoggingTests PRIVATE Cue.EditorHost Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Logging.Host COMMAND CueHostLoggingTests)
    set_tests_properties(Cue.Logging.Host PROPERTIES TIMEOUT 30)
endif()

add_executable(CuePlatformHeaderCompile Platform/PublicHeaderCompile.cpp)
target_link_libraries(CuePlatformHeaderCompile PRIVATE Cue.Platform)
add_test(NAME Cue.Platform.PublicHeaders COMMAND CuePlatformHeaderCompile)

# Queue の公開契約を DX12／Win32 の実装 Header なしで Compile する
add_executable(CueRHIQueueHeaderCompile Renderer/RHIQueueHeaderCompile.cpp)
target_link_libraries(CueRHIQueueHeaderCompile PRIVATE Cue.Renderer.RHI)
add_test(NAME Cue.Renderer.RHI.QueueHeader COMMAND CueRHIQueueHeaderCompile)

# GPU への先行数、取消と Device Lost を Native Device なしで確認する
add_executable(CueGpuFrameQueueTests Renderer/GpuFrameQueueTests.cpp)
target_link_libraries(CueGpuFrameQueueTests PRIVATE Cue.Renderer.RHI)
add_test(NAME Cue.Renderer.RHI.GpuFrameQueue COMMAND CueGpuFrameQueueTests)

# Pass の依存関係と論理 Resource 寿命を Backend なしで検証する
add_executable(CueFrameGraphBuilderTests Renderer/FrameGraphBuilderTests.cpp)
target_link_libraries(CueFrameGraphBuilderTests PRIVATE Cue.Renderer.FrameGraph)
add_test(NAME Cue.Renderer.FrameGraph.Builder COMMAND CueFrameGraphBuilderTests)

    # 旧 Pass の setup、名前付き Resource 参照、依存順を確認する
    add_executable(CueFrameGraphTests Renderer/FrameGraphTests.cpp)
    target_link_libraries(CueFrameGraphTests PRIVATE Cue.Renderer.Passes)
    add_test(NAME Cue.Renderer.FrameGraph.Passes COMMAND CueFrameGraphTests)

# Build の Pipeline 生成・設定伝達・失敗回収を Backend なしで検証する
add_executable(CueFrameGraphPipelineTests Renderer/FrameGraphPipelineTests.cpp)
target_link_libraries(CueFrameGraphPipelineTests PRIVATE Cue.Renderer.Passes)
add_test(NAME Cue.Renderer.FrameGraph.Pipelines COMMAND CueFrameGraphPipelineTests)

if(WIN32)
    add_executable(CueFileSystemTests Platform/FileSystemTests.cpp)
    target_link_libraries(CueFileSystemTests PRIVATE Cue.Platform.Windows Cue.WindowsHost Cue.Foundation.Windows)
    add_test(NAME Cue.Platform.Windows.FileSystem COMMAND CueFileSystemTests)
    set_tests_properties(Cue.Platform.Windows.FileSystem PROPERTIES TIMEOUT 15)

    add_executable(CueWindowsAsyncFileTests Platform/WindowsAsyncFileTests.cpp)
    target_link_libraries(CueWindowsAsyncFileTests PRIVATE Cue.Platform.Windows Cue.Foundation.Windows Threads::Threads)
    add_test(NAME Cue.Platform.Windows.AsyncFile COMMAND CueWindowsAsyncFileTests)
    set_tests_properties(Cue.Platform.Windows.AsyncFile PROPERTIES TIMEOUT 30)

    # Project の実 File 読み込みと起動引数の検証は GPU を作らず確認する
    add_executable(CueProjectTests Project/ProjectTests.cpp)
    target_link_libraries(CueProjectTests PRIVATE Cue.Project Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Project.Loading COMMAND CueProjectTests)
    set_tests_properties(Cue.Project.Loading PROPERTIES TIMEOUT 15)
    add_executable(CueEditorLaunchOptionsTests Editor/EditorLaunchOptionsTests.cpp)
    target_link_libraries(CueEditorLaunchOptionsTests PRIVATE Cue.EditorHost)
    add_test(NAME Cue.Editor.ProjectArguments COMMAND CueEditorLaunchOptionsTests)
    # 共通 Factory から DX12 Backend を生成し、Device の所有と停止を検証する
    add_executable(CueDX12BackendTests Renderer/DX12BackendTests.cpp)
    target_link_libraries(CueDX12BackendTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.Backend COMMAND CueDX12BackendTests)
    set_tests_properties(Cue.Renderer.DX12.Backend PROPERTIES TIMEOUT 15)

    # Device 作成を WindowHost と独立して実 Adapter または WARP で検証する
    add_executable(CueDX12RenderDeviceTests Renderer/DX12RenderDeviceTests.cpp)
    target_link_libraries(CueDX12RenderDeviceTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.RenderDevice COMMAND CueDX12RenderDeviceTests)

    # DXR 1.1 非対応の環境では通常の Renderer テストを維持し、実機専用の照合だけをスキップする
    add_executable(CueDX12RaySceneTests Renderer/DX12RaySceneTests.cpp)
    target_link_libraries(CueDX12RaySceneTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.RayScene COMMAND CueDX12RaySceneTests)
    # 実機の応答が途絶えたときは原因の試験名と進捗を残して失敗させる
    set_tests_properties(Cue.Renderer.DX12.RayScene PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    set_tests_properties(Cue.Renderer.DX12.RenderDevice PROPERTIES TIMEOUT 15)

    # WARP の実 Window で Back Buffer、RTV、VSync とティアリング設定を検証する
    add_executable(CueDX12SwapChainTests Renderer/DX12SwapChainTests.cpp)
    target_link_libraries(CueDX12SwapChainTests PRIVATE Cue.Renderer.DX12 Cue.Platform.Windows)
    add_test(NAME Cue.Renderer.DX12.SwapChain COMMAND CueDX12SwapChainTests)
    set_tests_properties(Cue.Renderer.DX12.SwapChain PROPERTIES TIMEOUT 20)

    # 実 DXC と WARP で Pipeline の失敗、Handle と Manager 破棄後の GPU 利用を確認する
    add_executable(CueDX12PipelineManagerTests Renderer/DX12PipelineManagerTests.cpp)
    target_link_libraries(CueDX12PipelineManagerTests PRIVATE Cue.Renderer.DX12 Cue.Platform.Windows Cue.Foundation.Windows)
    target_compile_definitions(CueDX12PipelineManagerTests PRIVATE
        CUE_TEST_SHADER_PATH="${CMAKE_CURRENT_SOURCE_DIR}/Renderer/Shaders/PipelineValidation.hlsl")
    add_test(NAME Cue.Renderer.DX12.PipelineManager COMMAND CueDX12PipelineManagerTests)
    set_tests_properties(Cue.Renderer.DX12.PipelineManager PROPERTIES TIMEOUT 30)

    # Descriptor Heap の生成、世代付き再利用と並行貸出を WARP で検証する
    add_executable(CueDX12DescriptorAllocatorTests Renderer/DX12DescriptorAllocatorTests.cpp)
    target_link_libraries(CueDX12DescriptorAllocatorTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.DescriptorAllocator COMMAND CueDX12DescriptorAllocatorTests)
    set_tests_properties(Cue.Renderer.DX12.DescriptorAllocator PROPERTIES TIMEOUT 15)

    # View の Device 所属、Mip 範囲、容量と異常系の Slot 保全を WARP で確認する
    add_executable(CueDX12ViewManagerTests Renderer/DX12ViewManagerTests.cpp)
    target_link_libraries(CueDX12ViewManagerTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.ViewManager COMMAND CueDX12ViewManagerTests)
    set_tests_properties(Cue.Renderer.DX12.ViewManager PROPERTIES TIMEOUT 15)

    # 複数 Queue の貸出、GPU Fence 同期、返却後の再利用を WARP で検証する
    add_executable(CueDX12QueuePoolTests Renderer/DX12QueuePoolTests.cpp)
    target_link_libraries(CueDX12QueuePoolTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.QueuePool COMMAND CueDX12QueuePoolTests)
    # Device 喪失は他の試験と Device を共有しない別 Process で再現する
    add_test(NAME Cue.Renderer.DX12.DeviceLostWait COMMAND CueDX12QueuePoolTests --device-lost)
    set_tests_properties(Cue.Renderer.DX12.DeviceLostWait PROPERTIES TIMEOUT 10)
    set_tests_properties(Cue.Renderer.DX12.QueuePool PROPERTIES TIMEOUT 15)

    # Command Context の提出と Fence 完了後再利用を WARP の実コピーで確認する
    add_executable(CueDX12CommandPoolTests Renderer/DX12CommandPoolTests.cpp)
    target_link_libraries(CueDX12CommandPoolTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.CommandPool COMMAND CueDX12CommandPoolTests)
    set_tests_properties(Cue.Renderer.DX12.CommandPool PROPERTIES TIMEOUT 15)

    # Resource の Heap 用途、CPU 範囲検証と GPU 転送を WARP で確認する
    add_executable(CueDX12GpuResourceTests Renderer/DX12GpuResourceTests.cpp)
    target_link_libraries(CueDX12GpuResourceTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.GpuResource COMMAND CueDX12GpuResourceTests)
    set_tests_properties(Cue.Renderer.DX12.GpuResource PROPERTIES TIMEOUT 15)

    # ResourcePool の世代、Access 競合、遅延破棄と WARP 実コピーを検証する
    add_executable(CueDX12GpuResourcePoolTests Renderer/DX12GpuResourcePoolTests.cpp)
    target_link_libraries(CueDX12GpuResourcePoolTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.GpuResourcePool COMMAND CueDX12GpuResourcePoolTests)
    set_tests_properties(Cue.Renderer.DX12.GpuResourcePool PROPERTIES TIMEOUT 15)

    # Placed Heap の Alignment、非重複、再利用と WARP 実コピーを確認する
    add_executable(CueDX12PlacedResourceAllocatorTests Renderer/DX12PlacedResourceAllocatorTests.cpp)
    target_link_libraries(CueDX12PlacedResourceAllocatorTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.PlacedResourceAllocator COMMAND CueDX12PlacedResourceAllocatorTests)
    set_tests_properties(Cue.Renderer.DX12.PlacedResourceAllocator PROPERTIES TIMEOUT 15)

    # Graph の寿命から同じ Heap 領域を共有し、Activation と GPU Copy を WARP で確認する
    add_executable(CueDX12FrameGraphResourcesTests Renderer/DX12FrameGraphResourcesTests.cpp)
    target_link_libraries(CueDX12FrameGraphResourcesTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.FrameGraphResources COMMAND CueDX12FrameGraphResourcesTests)
    set_tests_properties(Cue.Renderer.DX12.FrameGraphResources PROPERTIES TIMEOUT 15)

    # Graph の一時 Texture を枠ごとに物理化し、WARP の Clear 結果を読み戻す
    add_executable(CueDX12FrameGraphFramesTests Renderer/DX12FrameGraphFramesTests.cpp)
    target_link_libraries(CueDX12FrameGraphFramesTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.FrameGraphFrames COMMAND CueDX12FrameGraphFramesTests)
    set_tests_properties(Cue.Renderer.DX12.FrameGraphFrames PROPERTIES TIMEOUT 15)

    # 旧 Pass 契約による Clear と表示の Barrier および WARP Back Buffer 画素を確認する
    add_executable(CueDX12MainFrameGraphTests Renderer/DX12MainFrameGraphTests.cpp)
    target_include_directories(CueDX12MainFrameGraphTests PRIVATE ../Source/Renderer/DX12/Private)
    target_link_libraries(CueDX12MainFrameGraphTests PRIVATE Cue.Renderer.DX12 Cue.Renderer.SceneRender
                                                               Cue.RenderData Cue.Platform.Windows)
    target_compile_definitions(CueDX12MainFrameGraphTests PRIVATE
        CUE_TEST_DIAGNOSTICS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/Renderer/Shaders/GpuDiagnostics.hlsl"
        CUE_TEST_SHADER_PATH="${CMAKE_CURRENT_SOURCE_DIR}/Renderer/Shaders/PipelineValidation.hlsl")
    add_test(NAME Cue.Renderer.DX12.MainFrameGraph COMMAND CueDX12MainFrameGraphTests)
    set_tests_properties(Cue.Renderer.DX12.MainFrameGraph PROPERTIES TIMEOUT 20)
    # 表示解像度ごとに日本語の字形と配置を実際の BackBuffer から読み戻す
    add_test(NAME Cue.Renderer.DX12.GameUiResolution COMMAND CueDX12MainFrameGraphTests --game-ui)
    set_tests_properties(Cue.Renderer.DX12.GameUiResolution PROPERTIES TIMEOUT 90)

    # 論理 Barrier と Pass を実 Command List に記録し、WARP の転送結果を確認する
    add_executable(CueDX12FrameGraphExecutorTests Renderer/DX12FrameGraphExecutorTests.cpp)
    target_link_libraries(CueDX12FrameGraphExecutorTests PRIVATE Cue.Renderer.DX12)
    add_test(NAME Cue.Renderer.DX12.FrameGraphExecutor COMMAND CueDX12FrameGraphExecutorTests)
    set_tests_properties(Cue.Renderer.DX12.FrameGraphExecutor PROPERTIES TIMEOUT 15)

    # Runtime と Host は実際の Windows Service と Window で検証する
    add_executable(CueRuntimeTests Runtime/RuntimeTests.cpp)
    target_link_libraries(CueRuntimeTests PRIVATE Cue.Runtime Cue.Platform.Windows)
    add_test(NAME Cue.Runtime.Windowless COMMAND CueRuntimeTests)

    # 実際の出力先や専用 GPU がなくても代替経路の判定を検証する
    add_executable(CueSessionAudioTests Platform/SessionAudioTests.cpp)
    target_link_libraries(CueSessionAudioTests PRIVATE Cue.WindowsHost)
    add_test(NAME Cue.WindowsHost.SessionAudio COMMAND CueSessionAudioTests)

    # 物理出力のない CI と実デバイスでの切替成功を区別する
    add_executable(CueSpatialAudioTests Platform/SpatialAudioTests.cpp)
    target_link_libraries(CueSpatialAudioTests PRIVATE Cue.Audio.Windows)
    add_test(NAME Cue.Audio.Spatial COMMAND CueSpatialAudioTests)

    add_executable(CueAudioEndpointTests Platform/AudioEndpointTests.cpp)
    target_link_libraries(CueAudioEndpointTests PRIVATE Cue.Audio.Windows Cue.Foundation.Windows ole32)
    add_test(NAME Cue.Audio.Endpoints COMMAND CueAudioEndpointTests)
    set_tests_properties(Cue.Audio.Endpoints PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
    add_dependencies(CueAudioEndpointTests CueAssetCooker)
    add_test(NAME Cue.Audio.LoopCook COMMAND "${CMAKE_COMMAND}"
        "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DCUE_FIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/AudioLoop/$<CONFIG>"
        "-DCUE_TEST_EXE=$<TARGET_FILE:CueAudioEndpointTests>"
        "-DCUE_ASSET_COOKER=$<TARGET_FILE:CueAssetCooker>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/Assets/AudioLoopTests.cmake")
    add_executable(CueHardwareTests Platform/HardwareTests.cpp)
    target_link_libraries(CueHardwareTests PRIVATE Cue.WindowsHost)
    add_test(NAME Cue.WindowsHost.Hardware COMMAND CueHardwareTests)

    add_executable(CueWindowsHostTests Platform/WindowsHostTests.cpp)
    # 設定の要求値と容量の契約を Window 生成前に確認する
    add_executable(CuePerformanceSettingsTests Platform/PerformanceSettingsTests.cpp)
    target_link_libraries(CuePerformanceSettingsTests PRIVATE Cue.WindowsHost Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.WindowsHost.PerformanceSettings COMMAND CuePerformanceSettingsTests)
    # WIC で読み込む Texture を実ファイルで差し替え、再利用と再読込を検証する
    add_executable(CueProjectTextureCacheTests Platform/ProjectTextureCacheTests.cpp)
    target_link_libraries(CueProjectTextureCacheTests PRIVATE
        Cue.WindowsHost Cue.Assets Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.WindowsHost.TextureCache COMMAND CueProjectTextureCacheTests)
    add_executable(CueProductSceneAssetsTests Platform/ProductSceneAssetsTests.cpp)
    target_link_libraries(CueProductSceneAssetsTests PRIVATE Cue.WindowsHost Cue.Scene Cue.Assets)
    add_test(NAME Cue.WindowsHost.ProductSceneAssets COMMAND CueProductSceneAssetsTests)
    add_executable(CueSceneStreamingTests GameRuntime/SceneStreamingTests.cpp)
    target_link_libraries(CueSceneStreamingTests PRIVATE
        Cue.GameRuntime Cue.Script Cue.Assets Cue.Jobs Cue.Platform.Windows)
    add_test(NAME Cue.GameRuntime.SceneStreaming COMMAND CueSceneStreamingTests)
    add_executable(CueGameVisualTests GameRuntime/GameVisualTests.cpp)
    target_link_libraries(CueGameVisualTests PRIVATE Cue.GameRuntime Cue.Script Cue.Assets Cue.Jobs Cue.Platform.Windows)
    add_test(NAME Cue.GameRuntime.VisualChanges COMMAND CueGameVisualTests)
    set_tests_properties(Cue.GameRuntime.SceneStreaming PROPERTIES TIMEOUT 10)
    target_link_libraries(CueWindowsHostTests PRIVATE Cue.Jobs Cue.WindowsHost Cue.Platform.Windows Cue.Renderer.DX12)
    add_test(NAME Cue.WindowsHost.Lifecycle COMMAND CueWindowsHostTests --lifecycle)
    add_test(NAME Cue.WindowsHost.InputPacing COMMAND CueWindowsHostTests --pacing)
    add_test(NAME Cue.WindowsHost.ResizeLifecycle COMMAND CueWindowsHostTests --resize)
    add_test(NAME Cue.WindowsHost.WaitStop COMMAND CueWindowsHostTests --wait-stop)
    add_test(NAME Cue.WindowsHost.Display COMMAND CueWindowsHostTests --display)
    set_tests_properties(Cue.WindowsHost.Display PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    set_tests_properties(Cue.WindowsHost.Lifecycle Cue.WindowsHost.InputPacing Cue.WindowsHost.ResizeLifecycle
        Cue.WindowsHost.WaitStop PROPERTIES TIMEOUT 10)
    add_test(NAME Cue.WindowsHost.StartupGraph COMMAND CueWindowsHostTests --startup-graph)
    set_tests_properties(Cue.WindowsHost.StartupGraph PROPERTIES TIMEOUT 15)
    add_test(NAME Cue.WindowsHost.StartupContent COMMAND CueWindowsHostTests --startup-content)
    set_tests_properties(Cue.WindowsHost.StartupContent PROPERTIES TIMEOUT 15)
    add_test(NAME Cue.WindowsHost.FrameJobs COMMAND CueWindowsHostTests --frame-jobs)
    set_tests_properties(Cue.WindowsHost.FrameJobs PROPERTIES TIMEOUT 15)

    add_executable(CueFrameControllerTests Runtime/FrameControllerTests.cpp)
    target_link_libraries(CueFrameControllerTests PRIVATE Cue.Runtime.Frame Cue.Platform.Windows)
    add_test(NAME Cue.Runtime.FrameController COMMAND CueFrameControllerTests)

    # 表示同期の期限計算、Fallback、単一 Thread の非待機通知を検証する
    add_executable(CueFramePacingTests Runtime/FramePacingTests.cpp)
    target_link_libraries(CueFramePacingTests PRIVATE Cue.Runtime.Frame Cue.Platform.Windows)
    add_test(NAME Cue.Runtime.FramePacing COMMAND CueFramePacingTests)

    # 固定 Tick と描画 Frame の分離、補間、過負荷上限と周期切替を確認する
    add_executable(CueSimulationTests Runtime/SimulationTests.cpp)
    target_link_libraries(CueSimulationTests PRIVATE Cue.Runtime.Frame Cue.Platform.Windows)
    add_test(NAME Cue.Runtime.Simulation COMMAND CueSimulationTests)

    set_tests_properties(Cue.Runtime.FrameController PROPERTIES TIMEOUT 5)

    add_executable(CueWindowsThreadServicesTests Platform/WindowsThreadServicesTests.cpp)
    target_link_libraries(CueWindowsThreadServicesTests PRIVATE Cue.Platform.Windows)
    add_test(NAME Cue.Platform.Windows.Threading COMMAND CueWindowsThreadServicesTests)
    set_tests_properties(Cue.Platform.Windows.Threading PROPERTIES TIMEOUT 5)

    add_executable(CueJobSystemTests Jobs/JobSystemTests.cpp)
    target_link_libraries(CueJobSystemTests PRIVATE Cue.Jobs Cue.Platform.Windows Cue.CpuMemory)
    add_test(NAME Cue.Jobs.System COMMAND CueJobSystemTests)
    set_tests_properties(Cue.Jobs.System PROPERTIES TIMEOUT 15)

    # 実 Worker と描画 Snapshot の抽出を同じ World 更新経路で検証する
    add_executable(CueWorldParallelTests Runtime/WorldParallelTests.cpp)
    target_link_libraries(CueWorldParallelTests PRIVATE Cue.Runtime Cue.SceneRuntime Cue.Jobs Cue.Platform.Windows)
    add_test(NAME Cue.Runtime.WorldParallel COMMAND CueWorldParallelTests)
    set_tests_properties(Cue.Runtime.WorldParallel PROPERTIES TIMEOUT 20)

    add_executable(CueWindowsEnvironmentTests Platform/WindowsEnvironmentTests.cpp)
    target_link_libraries(CueWindowsEnvironmentTests PRIVATE Cue.Platform.Windows)
    add_test(NAME Cue.Platform.Windows.Environment COMMAND CueWindowsEnvironmentTests)
    set_tests_properties(Cue.Platform.Windows.Environment PROPERTIES TIMEOUT 5)

    add_executable(CueWindowsUtfConversionTests Foundation/WindowsUtfConversionTests.cpp)
    target_link_libraries(CueWindowsUtfConversionTests PRIVATE Cue.Foundation.Windows)
    add_test(NAME Cue.Foundation.Windows.UtfConversion COMMAND CueWindowsUtfConversionTests)
    add_executable(CueWindowsCommandLineTests Foundation/WindowsCommandLineTests.cpp)
    target_link_libraries(CueWindowsCommandLineTests PRIVATE Cue.Foundation.Windows)
    add_test(NAME Cue.Foundation.Windows.CommandLine COMMAND CueWindowsCommandLineTests)

    add_executable(CueWindowsWindowLifecycleTests Platform/WindowsWindowLifecycleTests.cpp)
    target_link_libraries(CueWindowsWindowLifecycleTests PRIVATE Cue.Platform.Windows user32)
    add_test(NAME Cue.Platform.Windows.Lifecycle COMMAND CueWindowsWindowLifecycleTests)
    add_executable(CueWindowsGameInputTests Platform/WindowsGameInputTests.cpp)
    target_link_libraries(CueWindowsGameInputTests PRIVATE Cue.Platform.Windows)
    target_include_directories(CueWindowsGameInputTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../Source/Platform/Windows/Private")
    add_test(NAME Cue.Platform.Windows.GameInput COMMAND CueWindowsGameInputTests)

    # 製品 Window の表示、状態変更、Close を別 Process から確認する
    add_executable(CueWindowsHostProcessTests Platform/WindowsHostProcessTests.cpp)
    add_dependencies(CueWindowsHostProcessTests CueWindowsHost)
    target_compile_features(CueWindowsHostProcessTests PRIVATE cxx_std_20)
    target_link_libraries(CueWindowsHostProcessTests PRIVATE user32)
    add_test(NAME Cue.WindowsHost.Process COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueWindowsHost>)
    add_test(NAME Cue.WindowsHost.ResizeMinimizeRestore
             COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueWindowsHost> --resize)
    set_tests_properties(Cue.WindowsHost.Process PROPERTIES TIMEOUT 7)
    set_tests_properties(Cue.WindowsHost.ResizeMinimizeRestore PROPERTIES TIMEOUT 20)

    # Docking API と公式 Backend の構成別 Library が利用できることを確認する
    add_executable(CueImGuiDependencyTests Editor/ImGuiDependencyTests.cpp)
    target_link_libraries(CueImGuiDependencyTests PRIVATE Cue.EditorHost imgui::imgui)
    add_test(NAME Cue.Editor.ImGuiDependency COMMAND CueImGuiDependencyTests)
    set_tests_properties(Cue.Editor.ImGuiDependency PROPERTIES TIMEOUT 5)

    # Handler の消費 / 例外が Window Lifecycle を壊さず、所有 Token で解除できることを確認する
    add_executable(CueWindowsMessageHandlerTests Platform/WindowsMessageHandlerTests.cpp)
    target_link_libraries(CueWindowsMessageHandlerTests PRIVATE Cue.Platform.Windows)
    add_test(NAME Cue.Platform.Windows.MessageHandler COMMAND CueWindowsMessageHandlerTests)
    set_tests_properties(Cue.Platform.Windows.MessageHandler PROPERTIES TIMEOUT 10)

    # Context、CPU 描画 Data、入力接続、Layout 保存と失敗回収を GPU Backend なしで検証する
    add_executable(CueImGuiManagerTests Editor/ImGuiManagerTests.cpp)
    target_link_libraries(CueImGuiManagerTests PRIVATE Cue.EditorHost Cue.Platform.Windows imgui::imgui)
    add_test(NAME Cue.Editor.ImGuiManager COMMAND CueImGuiManagerTests)
    set_tests_properties(Cue.Editor.ImGuiManager PROPERTIES TIMEOUT 15)

    # 公式 DX12 の実画素、動的 Texture、容量不足回復と終了後の GPU Object を検証する
    add_executable(CueImGuiDX12BackendTests Editor/ImGuiDX12BackendTests.cpp)
    target_link_libraries(CueImGuiDX12BackendTests PRIVATE Cue.EditorHost Cue.Renderer.DX12 Cue.Platform.Windows imgui::imgui)
    add_test(NAME Cue.Editor.ImGuiDX12Backend COMMAND CueImGuiDX12BackendTests)
    add_test(NAME Cue.Editor.ImGuiDX12Backend.Warp COMMAND CueImGuiDX12BackendTests --warp)
    set_tests_properties(Cue.Editor.ImGuiDX12Backend Cue.Editor.ImGuiDX12Backend.Warp PROPERTIES TIMEOUT 30)

    # Editor が所有する Pass の宣言、失敗伝播と Adapter 寿命を GPU なしで検証する
    add_executable(CueImGuiPassTests Editor/ImGuiPassTests.cpp)
    target_link_libraries(CueImGuiPassTests PRIVATE Cue.EditorHost)
    add_test(NAME Cue.Editor.ImGuiPass COMMAND CueImGuiPassTests)

    # Editor の既定 Thread 構成と失敗時停止を実 Window で確認する
    add_executable(CueEditorHostTests Editor/EditorHostTests.cpp)
    add_executable(CueEditorSceneTests Editor/EditorSceneTests.cpp)
    target_link_libraries(CueEditorSceneTests PRIVATE Cue.EditorHost Cue.Renderer.DX12)
    add_test(NAME Cue.EditorHost.Scene COMMAND CueEditorSceneTests)
    # WARP 喪失と再起動を同じ Process で検証するため、従来の起動 2 回分を確保する
    set_tests_properties(Cue.EditorHost.Scene PROPERTIES TIMEOUT 60)
    target_link_libraries(CueEditorHostTests PRIVATE Cue.EditorHost)
    add_test(NAME Cue.EditorHost.Lifecycle COMMAND CueEditorHostTests)
    set_tests_properties(Cue.EditorHost.Lifecycle PROPERTIES TIMEOUT 30)

    # 条件付きの編集値保持と容量変更時の依存値補正を GPU なしで検証する
    add_executable(CuePerformanceSettingsEditingTests Editor/PerformanceSettingsEditingTests.cpp)
    target_link_libraries(CuePerformanceSettingsEditingTests PRIVATE Cue.EditorHost Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Editor.PerformanceSettingsEditing COMMAND CuePerformanceSettingsEditingTests)

    # 実行中の CPU / GPU / 表示枠変更と単調 Frame ID の継続を確認する
    add_executable(CuePerformanceSettingsIntegrationTests Editor/PerformanceSettingsIntegrationTests.cpp)
    target_link_libraries(CuePerformanceSettingsIntegrationTests PRIVATE Cue.EditorHost Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.EditorHost.PerformanceSettings COMMAND CuePerformanceSettingsIntegrationTests)
    # 各設定切替で描画 Graph を再構築するため、WARP での合計時間を確保する。
    set_tests_properties(Cue.EditorHost.PerformanceSettings PROPERTIES TIMEOUT 600)

    # Editor 起動時の Workspace 生成が、追跡済み Sample の Directory に書き込まないようにする
    set(taskProjectFixtures "${CMAKE_CURRENT_BINARY_DIR}/ProjectFixtures")
    set(taskEditorSample "${taskProjectFixtures}/RotateCube")
    foreach(taskFile IN ITEMS RotateCube.cueproj Source/CMakeLists.txt Source/ScriptSources.cueide
                              Source/RotateCube.cs Content/Scenes/RotateCube.cuescene)
        configure_file("${PROJECT_SOURCE_DIR}/Samples/RotateCube/${taskFile}" "${taskEditorSample}/${taskFile}" COPYONLY)
    endforeach()
    # 共通の Process Fixture で Editor の Executable の表示と正常 Close を確認する
    add_dependencies(CueWindowsHostProcessTests CueEditorHost)
    add_test(NAME Cue.EditorHost.Process COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueEditorHost> --sustain
             "${taskEditorSample}/RotateCube.cueproj")
    add_test(NAME Cue.EditorHost.NoProject COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueEditorHost> --sustain)
    # GPU Resize の成否と区別し、Worker 表示中の Window 状態変更と終了応答を確認する
    add_test(NAME Cue.EditorHost.ResizeMinimizeRestore
             COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueEditorHost> --resize
             "${taskEditorSample}/RotateCube.cueproj")
    set_tests_properties(Cue.EditorHost.ResizeMinimizeRestore PROPERTIES TIMEOUT 270)
    # 実行 File の配置先とは別の CWD から、相対 Project 引数で起動する
    add_test(NAME Cue.EditorHost.ProjectRelative
             COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueEditorHost> --sustain "RotateCube/RotateCube.cueproj")
    set_tests_properties(Cue.EditorHost.ProjectRelative PROPERTIES
        WORKING_DIRECTORY "${taskProjectFixtures}")
    set_tests_properties(Cue.EditorHost.Process Cue.EditorHost.ResizeMinimizeRestore Cue.EditorHost.ProjectRelative
        PROPERTIES RESOURCE_LOCK EditorSampleWorkspace)
    # Windows の Command Line 分割も含め、日本語・空白を含む設定 File の起動を検証する
    set(taskProjectFixture "${CMAKE_CURRENT_BINARY_DIR}/ProjectFixtures/回転 Cube")
    file(MAKE_DIRECTORY "${taskProjectFixture}/Source" "${taskProjectFixture}/Content")
    # gameTarget 付き Project は Source の CMake Entry も持つ。成果物未生成でも編集は起動できる
    foreach(taskFile IN ITEMS CMakeLists.txt ScriptSources.cueide RotateCube.cs)
        configure_file("${PROJECT_SOURCE_DIR}/Samples/RotateCube/Source/${taskFile}"
                       "${taskProjectFixture}/Source/${taskFile}" COPYONLY)
    endforeach()
    configure_file("${PROJECT_SOURCE_DIR}/Samples/RotateCube/RotateCube.cueproj"
                   "${taskProjectFixture}/回転 Cube.cueproj" COPYONLY)
    file(MAKE_DIRECTORY "${taskProjectFixture}/Content/Scenes")
    configure_file("${PROJECT_SOURCE_DIR}/Samples/RotateCube/Content/Scenes/RotateCube.cuescene"
                   "${taskProjectFixture}/Content/Scenes/RotateCube.cuescene" COPYONLY)
    add_test(NAME Cue.EditorHost.ProjectUnicode
             COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueEditorHost> --sustain
                     "${taskProjectFixture}/回転 Cube.cueproj")
    # Window の表示と応答を合わせて 120 秒、終了まで 60 秒の上限に起動分の余裕を持たせる
    set_tests_properties(Cue.EditorHost.Process Cue.EditorHost.NoProject Cue.EditorHost.ProjectRelative
        Cue.EditorHost.ProjectUnicode PROPERTIES TIMEOUT 210)
    add_test(NAME Cue.EditorHost.ProjectMissingArgument
             COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueEditorHost> --project-failure)
    add_test(NAME Cue.EditorHost.ProjectMissingFile
             COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueEditorHost> --project-failure
                     "${taskProjectFixture}/Missing.cueproj")
    # 未対応 Version も GPU 初期化前の診断と終了 Code 1 で処理する
    file(READ "${PROJECT_SOURCE_DIR}/Samples/RotateCube/RotateCube.cueproj" taskProjectDescriptor)
    # 起動引数から開いた場合も、方式を省略した旧版と明示した旧版をどちらも拒否する
    foreach(taskMode IN ITEMS Unspecified Native)
        set(taskReplacement "")
        if(taskMode STREQUAL "Native")
            set(taskReplacement "scriptMode=native-cpp")
        endif()
        string(REPLACE "scriptMode=cue-runtime" "${taskReplacement}" taskLegacyProject "${taskProjectDescriptor}")
        file(WRITE "${taskProjectFixture}/Legacy${taskMode}.cueproj" "${taskLegacyProject}")
        add_test(NAME Cue.EditorHost.ProjectLegacy${taskMode}
                 COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueEditorHost> --project-failure
                         "${taskProjectFixture}/Legacy${taskMode}.cueproj")
        set_tests_properties(Cue.EditorHost.ProjectLegacy${taskMode} PROPERTIES TIMEOUT 15)
    endforeach()
    string(REPLACE "formatVersion=1" "formatVersion=2" taskUnsupportedProject "${taskProjectDescriptor}")
    file(WRITE "${taskProjectFixture}/Unsupported.cueproj" "${taskUnsupportedProject}")
    add_test(NAME Cue.EditorHost.ProjectUnsupportedVersion
             COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueEditorHost> --project-failure
                     "${taskProjectFixture}/Unsupported.cueproj")
    set_tests_properties(Cue.EditorHost.ProjectMissingArgument Cue.EditorHost.ProjectMissingFile
                         Cue.EditorHost.ProjectUnsupportedVersion PROPERTIES TIMEOUT 15)
    # Project の配置は正しくても、Scene 本文が不正なら表示基盤の生成前に拒否する
    file(READ "${PROJECT_SOURCE_DIR}/Samples/RotateCube/Content/Scenes/RotateCube.cuescene" taskSceneDescriptor)
    string(REGEX REPLACE "formatVersion=[0-9]+" "formatVersion=999" taskBadScene "${taskSceneDescriptor}")
    file(WRITE "${taskProjectFixture}/Content/Scenes/Unsupported.cuescene" "${taskBadScene}")
    string(REPLACE "RotateCube.cuescene" "Unsupported.cuescene" taskBadSceneProject "${taskProjectDescriptor}")
    file(WRITE "${taskProjectFixture}/UnsupportedScene.cueproj" "${taskBadSceneProject}")
    add_test(NAME Cue.EditorHost.SceneUnsupportedVersion
             COMMAND CueWindowsHostProcessTests $<TARGET_FILE:CueEditorHost> --project-failure
                     "${taskProjectFixture}/UnsupportedScene.cueproj")
    set_tests_properties(Cue.EditorHost.SceneUnsupportedVersion PROPERTIES TIMEOUT 15)
endif()

if(CUE_BUILD_PERFORMANCE_TOOLS)
    add_subdirectory(Performance)
endif()

# Script の保存・SDK・実行を分け、Native Game Code の失敗を World / Editor と混同しない
add_executable(CueScriptSdkTests Script/ScriptSdkTests.cpp)
target_link_libraries(CueScriptSdkTests PRIVATE Cue.Script)
add_test(NAME Cue.Script.Sdk COMMAND CueScriptSdkTests)

add_executable(CueInputActionMapTests Script/InputActionMapTests.cpp)
target_link_libraries(CueInputActionMapTests PRIVATE Cue.Script)
add_test(NAME Cue.Script.InputActions COMMAND CueInputActionMapTests)

add_executable(CueScriptRuntimeTests Script/ScriptRuntimeTests.cpp)
target_link_libraries(CueScriptRuntimeTests PRIVATE Cue.ScriptRuntime Cue.SceneRuntime Cue.CpuMemory Cue.Jobs Threads::Threads)
if(WIN32)
    target_link_libraries(CueScriptRuntimeTests PRIVATE Cue.Assets Cue.Platform.Windows)
endif()
add_test(NAME Cue.Script.Runtime COMMAND CueScriptRuntimeTests)

add_executable(CueSceneScriptTests Scene/SceneScriptTests.cpp)
target_link_libraries(CueSceneScriptTests PRIVATE Cue.Scene)
add_test(NAME Cue.Scene.Script COMMAND CueSceneScriptTests)

add_executable(CueEditorScriptTests Editor/EditorScriptTests.cpp)
target_link_libraries(CueEditorScriptTests PRIVATE Cue.Editor Threads::Threads)
add_test(NAME Cue.Editor.Script COMMAND CueEditorScriptTests)

if(WIN32)
    add_executable(CueProjectBuildContractTests Project/ProjectBuildContractTests.cpp)
    target_link_libraries(CueProjectBuildContractTests PRIVATE Cue.Project Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Project.BuildContract COMMAND CueProjectBuildContractTests)
    add_executable(CueGameBuildArtifactTests Project/GameBuildArtifactTests.cpp)
    target_link_libraries(CueGameBuildArtifactTests PRIVATE
        Cue.Project Cue.ProjectBuild Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Project.GameBuildArtifacts COMMAND CueGameBuildArtifactTests)

    # Build 対象の選択と、製品・Play 共通の実行契約を独立して確認する
    add_executable(CueGameBuildTargetTests Project/GameBuildTargetTests.cpp)
    target_link_libraries(CueGameBuildTargetTests PRIVATE Cue.ProjectBuild)
    add_test(NAME Cue.Project.GameBuildTarget COMMAND CueGameBuildTargetTests)
    add_executable(CueEditorBuildUiTests Editor/EditorBuildUiTests.cpp)
    target_link_libraries(CueEditorBuildUiTests PRIVATE Cue.Editor.Ui imgui::imgui)
    add_test(NAME Cue.Editor.BuildUi COMMAND CueEditorBuildUiTests)
    add_executable(CueEditorGameBuildTests EditorHost/EditorGameBuildTests.cpp)
    target_link_libraries(CueEditorGameBuildTests PRIVATE
        Cue.EditorHost Cue.Renderer.DX12 Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Editor.GameBuild COMMAND CueEditorGameBuildTests)
    set_tests_properties(Cue.Editor.GameBuild PROPERTIES TIMEOUT 30)
    cue_copy_shader_runtime(CueEditorGameBuildTests)
    # Window と GPU を維持する Project 再選択の所有権と失敗時保全を実 WARP で確認する
    add_executable(CueEditorProjectSwitchTests EditorHost/EditorProjectSwitchTests.cpp)
    target_link_libraries(CueEditorProjectSwitchTests PRIVATE
        Cue.EditorHost Cue.Renderer.DX12 Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Editor.ProjectSwitch COMMAND CueEditorProjectSwitchTests)
    # Single と Worker の各ケースが WARP Renderer を初期化する。
    set_tests_properties(Cue.Editor.ProjectSwitch PROPERTIES TIMEOUT 300)
    cue_copy_shader_runtime(CueEditorProjectSwitchTests)
    add_executable(CueEditorSceneViewDebugTests EditorHost/EditorSceneViewDebugTests.cpp)
    target_include_directories(CueEditorSceneViewDebugTests PRIVATE ../Source/EditorHost/Private)
    target_link_libraries(CueEditorSceneViewDebugTests PRIVATE Cue.Assets Cue.EditorHost Cue.Editor.Ui Cue.Renderer.SceneRender)
    add_test(NAME Cue.Editor.SceneViewDebug COMMAND CueEditorSceneViewDebugTests)
    add_executable(CueGameBuildServiceFixture WIN32 Project/GameBuildServiceFixture.cpp)
    target_link_libraries(CueGameBuildServiceFixture PRIVATE shell32)
    target_compile_features(CueGameBuildServiceFixture PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(CueGameBuildServiceFixture PRIVATE /utf-8)
    endif()
    add_executable(CueGameBuildServiceTests Project/GameBuildServiceTests.cpp)
    target_link_libraries(CueGameBuildServiceTests PRIVATE Cue.Project
        Cue.ProjectBuild.Windows Cue.Platform.Windows Cue.Foundation.Windows)
    add_dependencies(CueGameBuildServiceTests CueGameBuildServiceFixture)
    add_test(NAME Cue.Project.GameBuildService COMMAND CueGameBuildServiceTests $<TARGET_FILE:CueGameBuildServiceFixture>)
    set_tests_properties(Cue.Project.GameBuildService PROPERTIES TIMEOUT 45)
    add_test(NAME Cue.Project.GameSettingsParity
        COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_SOURCE_DIR}/Project/AppSettings"
            -B "${CMAKE_CURRENT_BINARY_DIR}/GameSettingsParity/$<CONFIG>" -G "${CMAKE_GENERATOR}"
            "-DCUE_GAME_SETTINGS_TEST=$<TARGET_FILE:CueGameBuildServiceTests>")
    add_executable(CueScriptSourceTests EditorIde/ScriptSourceTests.cpp)
    target_link_libraries(CueScriptSourceTests PRIVATE
        Cue.EditorIde Cue.Project Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.EditorIde.ScriptSource COMMAND CueScriptSourceTests)
    add_executable(CueScriptCreationTests EditorIde/ScriptCreationTests.cpp)
    target_link_libraries(CueScriptCreationTests PRIVATE
        Cue.EditorIde Cue.Project Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.EditorIde.ScriptCreation COMMAND CueScriptCreationTests)
    add_executable(CueIdeBridgeFixture WIN32 EditorIde/IdeBridgeFixture.cpp)
    target_link_libraries(CueIdeBridgeFixture PRIVATE shell32)
    target_compile_features(CueIdeBridgeFixture PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(CueIdeBridgeFixture PRIVATE /utf-8)
    endif()
    add_executable(CueWindowsIdeServiceTests EditorIde/WindowsIdeServiceTests.cpp)
    target_link_libraries(CueWindowsIdeServiceTests PRIVATE
        Cue.EditorIde.Windows Cue.Platform.Windows Cue.Foundation.Windows)
    add_dependencies(CueWindowsIdeServiceTests CueIdeBridgeFixture Cue.VisualStudioBridge)
    add_test(NAME Cue.EditorIde.WindowsService COMMAND CueWindowsIdeServiceTests $<TARGET_FILE:CueIdeBridgeFixture>)
    set_tests_properties(Cue.EditorIde.WindowsService PROPERTIES TIMEOUT 15)
    get_property(taskVisualStudioBridge GLOBAL PROPERTY CUE_VISUAL_STUDIO_BRIDGE_EXE)
    add_test(NAME Cue.EditorIde.BridgeInvalidArguments COMMAND "${taskVisualStudioBridge}" --invalid)
    set_tests_properties(Cue.EditorIde.BridgeInvalidArguments PROPERTIES WILL_FAIL TRUE TIMEOUT 10)
    add_test(NAME Cue.EditorIde.BridgeWorkspace COMMAND pwsh -NoProfile -File
        "${CMAKE_CURRENT_SOURCE_DIR}/EditorIde/BridgeWorkspaceTests.ps1" -Bridge "${taskVisualStudioBridge}")
    set_tests_properties(Cue.EditorIde.BridgeWorkspace PROPERTIES TIMEOUT 15)
    # 実 VS 検証は明示 Mode だけで行う。通常 Build でも診断用の入口を作る
    add_executable(CueScriptDebugPlayTests Script/ScriptDebugPlayTests.cpp)
    target_include_directories(CueScriptDebugPlayTests PRIVATE ../Source/ScriptPlay/Private)
    target_link_libraries(CueScriptDebugPlayTests PRIVATE Cue.ScriptPlay Cue.Scene Cue.EditorIde.Windows
        Cue.Platform.Windows Cue.Foundation.Windows)
    add_dependencies(CueScriptDebugPlayTests CuePlayHost)
    add_executable(CueEditorScriptControllerTests EditorHost/EditorScriptControllerTests.cpp)
    target_include_directories(CueEditorScriptControllerTests PRIVATE "${PROJECT_SOURCE_DIR}/Engine/Source/EditorHost/Private")
    target_link_libraries(CueEditorScriptControllerTests PRIVATE Cue.EditorHost Cue.EditorIde Cue.ProjectBuild
        Cue.ScriptPlay Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Editor.ScriptController COMMAND CueEditorScriptControllerTests)
    add_executable(CueEditorGameSettingsTests EditorHost/EditorGameSettingsTests.cpp)
    target_include_directories(CueEditorGameSettingsTests PRIVATE "${PROJECT_SOURCE_DIR}/Engine/Source/EditorHost/Private")
    target_link_libraries(CueEditorGameSettingsTests PRIVATE
        Cue.EditorHost Cue.Editor.Ui Cue.ProjectBuild Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Editor.GameSettings COMMAND CueEditorGameSettingsTests)
    add_executable(CueEditorAssetBrowserTests EditorHost/EditorAssetBrowserTests.cpp)
    target_include_directories(CueEditorAssetBrowserTests PRIVATE
        "${PROJECT_SOURCE_DIR}/Engine/Source/EditorHost/Private")
    target_link_libraries(CueEditorAssetBrowserTests PRIVATE Cue.EditorHost Cue.Editor.Ui
        Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Editor.AssetBrowser COMMAND CueEditorAssetBrowserTests)
    add_executable(CueGameStartupTests GameRuntime/GameStartupTests.cpp)
    target_link_libraries(CueGameStartupTests PRIVATE Cue.GameRuntime Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Runtime.GameStartup COMMAND CueGameStartupTests)

    # 3 形式の共通構文エラーが同じ入力位置を指すことを確認する
    add_executable(CueTextParserTests GameRuntime/TextParserTests.cpp)
    target_link_libraries(CueTextParserTests PRIVATE Cue.GameRuntime Cue.Project Cue.Scene Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Foundation.TextParser COMMAND CueTextParserTests)

    add_executable(CueSaveSlotsTests GameRuntime/SaveSlotsTests.cpp)
    target_link_libraries(CueSaveSlotsTests PRIVATE Cue.GameRuntime Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Runtime.SaveSlots COMMAND CueSaveSlotsTests)
    set_tests_properties(Cue.Runtime.SaveSlots PROPERTIES TIMEOUT 30)
    add_executable(CueGameSessionTests Runtime/GameSessionTests.cpp)
    target_link_libraries(CueGameSessionTests PRIVATE Cue.GameRuntime Cue.EffectAudio Threads::Threads)
    add_test(NAME Cue.Runtime.GameSession COMMAND CueGameSessionTests)
    # 同じ Script を Play 用 DLL と製品用の静的登録として実行し、物理通知と各更新の順序を照合する
    add_library(CueLifecycleGame SHARED Script/LifecycleGame.cpp)
    target_link_libraries(CueLifecycleGame PRIVATE Cue.Script)
    add_executable(CueLifecycleSessionTests Script/LifecycleSessionTests.cpp Script/LifecycleGame.cpp)
    target_link_libraries(CueLifecycleSessionTests PRIVATE Cue.GameRuntime Cue.ScriptRuntime.Windows Threads::Threads
        Cue.Platform.Windows Cue.Foundation.Windows)
    add_dependencies(CueLifecycleSessionTests CueLifecycleGame)
    add_test(NAME Cue.Script.LifecycleSession COMMAND CueLifecycleSessionTests $<TARGET_FILE:CueLifecycleGame>)
    if(MSVC)
        target_compile_options(CueLifecycleGame PRIVATE /utf-8)
        target_compile_options(CueLifecycleSessionTests PRIVATE /utf-8)
    endif()
    # 実際のサンプルを CueRuntime で変換し、Play と製品の共通 Session で入力と表示を確認する
    set(taskHudCompiler "${PROJECT_SOURCE_DIR}/Engine/Source/CueRuntime/Compiler")
    # 同じ固定の C# を .NET と生成 C++ で実行し、整数演算・例外・評価順の差を検出する
    file(GLOB taskCompilerInputs CONFIGURE_DEPENDS "${taskHudCompiler}/Compiler*.cs" "${taskHudCompiler}/Contract*.cs")
    # SDK と同じ変換を通して実行試験に結合する。登録名ごとに生成物を分離する
    function(cue_add_script_test_source a_target a_registration a_typeId)
        set(taskSource "${CMAKE_CURRENT_SOURCE_DIR}/Script/${a_registration}.cs")
        set(taskOutput "${CMAKE_CURRENT_BINARY_DIR}/${a_target}_${a_registration}.cpp")
        add_custom_command(OUTPUT "${taskOutput}"
            COMMAND pwsh -NoProfile -NonInteractive -File "${taskHudCompiler}/Compile.ps1"
                -Source "${taskSource}" -Output "${taskOutput}" -Registration "${a_registration}" -TypeId "${a_typeId}"
            DEPENDS "${taskSource}" "${taskHudCompiler}/Compile.ps1" ${taskCompilerInputs}
            VERBATIM)
        target_sources("${a_target}" PRIVATE "${taskOutput}")
        target_link_libraries("${a_target}" PRIVATE Cue.Script Cue.Memory)
    endfunction()
    # 別ファイルへの参照は製品と同じ登録表で解析し、生成した実体を同時にリンクする
    set(taskProjectMap "${CMAKE_CURRENT_SOURCE_DIR}/Script/Project")
    set(taskProjectCpp "${CMAKE_CURRENT_BINARY_DIR}/ScriptProject")
    add_custom_command(OUTPUT "${taskProjectCpp}/Script_Battle.cpp" "${taskProjectCpp}/Script_Observer.cpp"
        COMMAND pwsh -NoProfile -NonInteractive -File "${taskHudCompiler}/Compile.ps1"
            -SourceMap "${taskProjectMap}/ScriptSources.cueide" -Output "${taskProjectCpp}"
        DEPENDS "${taskProjectMap}/ScriptSources.cueide" "${taskProjectMap}/Battle.cs" "${taskProjectMap}/Observer.cs"
            "${taskHudCompiler}/Compile.ps1" ${taskCompilerInputs}
        VERBATIM)
    add_executable(CueScriptProjectTests Script/Project/ProjectTests.cpp
        "${taskProjectCpp}/Script_Battle.cpp" "${taskProjectCpp}/Script_Observer.cpp")
    target_link_libraries(CueScriptProjectTests PRIVATE Cue.GameRuntime Cue.Script Cue.Memory Threads::Threads)
    add_custom_command(OUTPUT "${taskProjectCpp}/Inventory.cpp"
        COMMAND pwsh -NoProfile -NonInteractive -File "${taskHudCompiler}/Compile.ps1"
            -Source "${taskHudCompiler}/Tests/Inventory.cs" -TypeId test.Inventory -Registration Inventory
            -Output "${taskProjectCpp}/Inventory.cpp"
        DEPENDS "${taskHudCompiler}/Tests/Inventory.cs" "${taskHudCompiler}/Compile.ps1" ${taskCompilerInputs}
        VERBATIM)
    target_sources(CueScriptProjectTests PRIVATE "${taskProjectCpp}/Inventory.cpp")
    add_test(NAME Cue.Script.Project COMMAND CueScriptProjectTests)
    add_test(NAME Cue.Script.ProjectCompiler COMMAND pwsh -NoProfile -NonInteractive
        -File "${taskHudCompiler}/Tests/VerifyProject.ps1")
    add_executable(CueScriptEngineApiTests Script/EngineApiTests.cpp)
    cue_add_script_test_source(CueScriptEngineApiTests EngineApiProbe test.EngineApiProbe)
    cue_add_script_test_source(CueScriptEngineApiTests EngineApiSurface test.EngineApiSurface)
    target_link_libraries(CueScriptEngineApiTests PRIVATE
        Cue.GameRuntime Cue.Platform.Windows Cue.Foundation.Windows Threads::Threads)
    add_test(NAME Cue.Script.EngineApi COMMAND CueScriptEngineApiTests)
    add_test(NAME Cue.Script.EngineApiCompiler COMMAND pwsh -NoProfile -NonInteractive
        -File "${taskHudCompiler}/Tests/VerifyEngineApi.ps1")
    set(taskArithmeticSource "${CMAKE_CURRENT_SOURCE_DIR}/Script/ScriptArithmetic.cs")
    set(taskArithmeticCpp "${CMAKE_CURRENT_BINARY_DIR}/ScriptArithmetic.cpp")
    add_custom_command(OUTPUT "${taskArithmeticCpp}"
        COMMAND pwsh -NoProfile -NonInteractive -File "${taskHudCompiler}/Compile.ps1"
            -Source "${taskArithmeticSource}" -Output "${taskArithmeticCpp}"
            -Registration ScriptArithmetic -TypeId test.Arithmetic
        DEPENDS "${taskArithmeticSource}" "${taskHudCompiler}/Compile.ps1"
            ${taskCompilerInputs}
        VERBATIM)
    add_executable(CueScriptArithmeticTests Script/ScriptArithmeticTests.cpp "${taskArithmeticCpp}")
    target_link_libraries(CueScriptArithmeticTests PRIVATE Cue.Script Cue.Memory)
    add_test(NAME Cue.Script.Arithmetic COMMAND pwsh -NoProfile -NonInteractive
        -File "${CMAKE_CURRENT_SOURCE_DIR}/Script/CompareScriptArithmetic.ps1"
        -Native "$<TARGET_FILE:CueScriptArithmeticTests>")
    set(taskHudSource "${PROJECT_SOURCE_DIR}/Samples/GameUI/Source/Hud.cs")
    set(taskHudCpp "${CMAKE_CURRENT_BINARY_DIR}/GameUiHud.cpp")
    add_custom_command(OUTPUT "${taskHudCpp}"
        COMMAND pwsh -NoProfile -NonInteractive -File "${taskHudCompiler}/Compile.ps1"
            -Source "${taskHudSource}" -Output "${taskHudCpp}" -Registration Hud -TypeId sample.Hud
        DEPENDS "${taskHudSource}" "${taskHudCompiler}/Compile.ps1"
            ${taskCompilerInputs}
        VERBATIM)
    add_executable(CueGameUiSessionTests GameRuntime/GameUiSessionTests.cpp "${taskHudCpp}")
    target_link_libraries(CueGameUiSessionTests PRIVATE Cue.GameRuntime Cue.Project Cue.Platform.Windows
        Cue.Foundation.Windows Threads::Threads)
    add_test(NAME Cue.GameUi.Session COMMAND CueGameUiSessionTests "${PROJECT_SOURCE_DIR}/Samples/GameUI/Content")
    add_executable(CueNavigationSessionTests Navigation/NavigationSessionTests.cpp)
    target_link_libraries(CueNavigationSessionTests PRIVATE Cue.GameRuntime Cue.Navigation Cue.SceneRuntime
        Cue.Jobs Cue.Platform.Windows Threads::Threads)
    add_test(NAME Cue.Navigation.Session COMMAND CueNavigationSessionTests
        "${PROJECT_SOURCE_DIR}/Samples/Navigation/Content/Scenes/Navigation.cuescene")

    get_property(taskConfiguredGame GLOBAL PROPERTY CUE_CONFIGURED_GAME_TARGET)
    get_property(taskConfiguredProject GLOBAL PROPERTY CUE_CONFIGURED_GAME_PROJECT)
    get_property(taskConfiguredProjectId GLOBAL PROPERTY CUE_CONFIGURED_GAME_PROJECT_ID)
    get_property(taskAppDirectory GLOBAL PROPERTY CUE_CONFIGURED_GAME_APP_DIRECTORY)
    if(taskConfiguredGame)
        add_dependencies(CueGameBuildArtifactTests Cue.GameProjectBuild)
        add_test(NAME Cue.Project.GameBuildArtifactIntegration COMMAND CueGameBuildArtifactTests
                 "${taskConfiguredProject}" "$<TARGET_FILE:${taskConfiguredGame}>")
        add_executable(CueEditorPlayServicesTests EditorHost/EditorPlayServicesTests.cpp)
        target_include_directories(CueEditorPlayServicesTests PRIVATE "${PROJECT_SOURCE_DIR}/Engine/Source/EditorHost/Private")
        target_link_libraries(CueEditorPlayServicesTests PRIVATE
            Cue.EditorHost Cue.ProjectBuild Cue.ScriptPlay Cue.Renderer.DX12
            Cue.Platform.Windows Cue.Foundation.Windows)
        add_dependencies(CueEditorPlayServicesTests Cue.GameProjectBuild CuePlayHost)
        add_test(NAME Cue.Editor.PlayConfiguration COMMAND CueEditorPlayServicesTests
                 $<TARGET_FILE:CuePlayHost> "${taskConfiguredProject}")
        set_tests_properties(Cue.Editor.PlayConfiguration PROPERTIES TIMEOUT 30)
        cue_copy_shader_runtime(CueEditorPlayServicesTests)
    endif()
    add_test(NAME Cue.Project.GameCMake COMMAND "${CMAKE_COMMAND}"
        "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DCUE_FIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/ProjectCMakeFixtures"
        "-DCUE_GENERATOR=${CMAKE_GENERATOR}"
        "-DCUE_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
        "-DCUE_CONFIGURATION=$<CONFIG>"
        -P "${PROJECT_SOURCE_DIR}/Engine/Tests/Project/GameProjectCMakeTests.cmake")
    set_tests_properties(Cue.Project.GameCMake PROPERTIES TIMEOUT 90)
    get_property(taskAppDxcDirectory GLOBAL PROPERTY CUE_DXC_RUNTIME_DIR)
    add_test(NAME Cue.Project.GameAppCMake COMMAND "${CMAKE_COMMAND}"
        "-DCUE_ASSET_COOKER=$<TARGET_FILE:CueAssetCooker>"
        "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DCUE_FIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/ProjectCMakeFixtures"
        "-DCUE_GENERATOR=${CMAKE_GENERATOR}"
        "-DCUE_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
        "-DCUE_CONFIGURATION=$<CONFIG>"
        "-DCUE_DXC_RUNTIME_DIR=${taskAppDxcDirectory}"
        -P "${PROJECT_SOURCE_DIR}/Engine/Tests/Project/GameAppCMakeTests.cmake")
    # Shader Cook、設定変更時の再パッケージ化と不正な入力設定での公開中止を順次検証する
    set_tests_properties(Cue.Project.GameAppCMake PROPERTIES TIMEOUT 600)
    add_test(NAME Cue.Project.GameSdkCMake COMMAND "${CMAKE_COMMAND}"
        "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DCUE_FIXTURE_ROOT=${PROJECT_SOURCE_DIR}/out/tests/GameSdk"
        "-DCUE_GENERATOR=${CMAKE_GENERATOR}"
        "-DCUE_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
        "-DCUE_CONFIGURATION=$<CONFIG>"
        "-DCUE_PIX_ARCHIVE=${CUE_PIX_ARCHIVE}"
        "-DCUE_DXC_ARCHIVE=${CUE_DXC_ARCHIVE}"
        -P "${PROJECT_SOURCE_DIR}/Engine/Tests/Project/GameSdkCMakeTests.cmake")
    set_tests_properties(Cue.Project.GameSdkCMake PROPERTIES TIMEOUT 180)
    add_test(NAME Cue.Project.GameLibraries COMMAND "${CMAKE_COMMAND}"
        -S "${CMAKE_CURRENT_SOURCE_DIR}/Project/GameLibraries"
        -B "${CMAKE_CURRENT_BINARY_DIR}/GameLibraryChecks"
        -G "${CMAKE_GENERATOR}" "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}")
    set_tests_properties(Cue.Project.GameLibraries PROPERTIES TIMEOUT 60)

    # Project の種類を問わず、完成した製品 App を別 Directory から検証できるようにする
    add_executable(CueGameAppProcessTests GameRuntime/GameAppProcessTests.cpp)
    target_link_libraries(CueGameAppProcessTests PRIVATE
        Cue.GameRuntime Cue.Platform.Windows Cue.Foundation.Windows user32 psapi)

    if(taskConfiguredProjectId STREQUAL "cd389aa1-7d21-459a-a692-c638ae7f0001"
       AND taskAppDirectory AND TARGET Cue.GameAppPackage)
        add_test(NAME Cue.GameApp.ProductAssets COMMAND pwsh -NoProfile -NonInteractive -File
            "${CMAKE_CURRENT_SOURCE_DIR}/GameRuntime/ProductAssetIntegrationTests.ps1"
            -AppDirectory "${taskAppDirectory}")
        set_tests_properties(Cue.GameApp.ProductAssets PROPERTIES LABELS integration TIMEOUT 100)
    endif()

    # 選択 Project が Sample 以外でも Engine のテスト群を構成できるよう、Sample 固有検証だけを条件化する
    if(taskConfiguredProjectId STREQUAL "7f533c49-d416-47ea-98c1-026822b1e6ed"
       AND TARGET RotateCubeGame AND TARGET RotateCubeGame.Static)
        if(taskAppDirectory AND TARGET Cue.GameAppPackage)
            # 配布物だけを別 Directory へ移し、可視描画・静的登録・回転・停止を検証する
            add_dependencies(CueGameAppProcessTests Cue.GameAppPackage)
            add_test(NAME Cue.GameApp.Relocated COMMAND CueGameAppProcessTests "${taskAppDirectory}")
            set_tests_properties(Cue.GameApp.Relocated PROPERTIES TIMEOUT 40)
        endif()
        add_executable(CueScriptModuleLoadingTests Script/ScriptModuleLoadingTests.cpp)
        target_link_libraries(CueScriptModuleLoadingTests PRIVATE Cue.ScriptRuntime.Windows Cue.SceneRuntime RotateCubeGame.Static)
        add_dependencies(CueScriptModuleLoadingTests RotateCubeGame)
        add_test(NAME Cue.Script.ModuleLoading COMMAND CueScriptModuleLoadingTests $<TARGET_FILE:RotateCubeGame>)
    endif()
    add_executable(CueEditorScriptUiTests Editor/EditorScriptUiTests.cpp)
    target_link_libraries(CueEditorScriptUiTests PRIVATE Cue.Editor.Ui imgui::imgui)
    add_test(NAME Cue.Editor.ScriptUi COMMAND CueEditorScriptUiTests)
    # 実際の登録 DLL、Inspector の履歴、Scene 永続化、Play 子を一つの入力で照合する
    add_library(CueReflectionGame SHARED Script/ReflectionGame.cpp)
    target_link_libraries(CueReflectionGame PRIVATE Cue.Script)
    set_target_properties(CueReflectionGame PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
    add_executable(CueReflectionPlayTests Script/ReflectionPlayTests.cpp)
    target_link_libraries(CueReflectionPlayTests PRIVATE Cue.Editor Cue.ScriptPlay Threads::Threads)
    add_dependencies(CueReflectionPlayTests CuePlayHost CueReflectionGame)
    add_test(NAME Cue.Script.ReflectionPlay COMMAND CueReflectionPlayTests
        $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:CueReflectionGame>)
    set_tests_properties(Cue.Script.ReflectionPlay PROPERTIES TIMEOUT 50)
    # Native Crash / Hang を Test Process へ持ち込まず、所有 Job の回収と再 Play を検証する
    add_library(CuePlayFailureGame SHARED Script/PlayFailureGame.cpp)
    target_link_libraries(CuePlayFailureGame PRIVATE Cue.Script)
    set_target_properties(CuePlayFailureGame PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
    if(MSVC)
        target_compile_options(CuePlayFailureGame PRIVATE /utf-8)
    endif()
    add_executable(CuePlayProtocolFixture WIN32 Script/PlayProtocolFixture.cpp)
    target_include_directories(CuePlayProtocolFixture PRIVATE ../Source/ScriptPlay/Private)
    target_compile_features(CuePlayProtocolFixture PRIVATE cxx_std_20)
    target_link_libraries(CuePlayProtocolFixture PRIVATE shell32)
    set_target_properties(CuePlayProtocolFixture PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
    if(MSVC)
        target_compile_options(CuePlayProtocolFixture PRIVATE /utf-8)
    endif()
    # Project 未選択の既定 Build でも、実 Editor / 子 Process の表示と Crash 分離を検証する
    add_executable(CueEditorEmbeddedPlayTests EditorHost/EditorEmbeddedPlayTests.cpp)
    target_link_libraries(CueEditorEmbeddedPlayTests PRIVATE
        Cue.EditorHost Cue.ScriptPlay Cue.Renderer.DX12 Cue.Platform.Windows Cue.Foundation.Windows)
    add_dependencies(CueEditorEmbeddedPlayTests CuePlayHost CuePlayFailureGame CuePlayProtocolFixture)
    target_link_libraries(CueEditorEmbeddedPlayTests PRIVATE Cue.CpuMemory)
    # 同じ Host で Play を開始・停止・再開し、Host 破棄後に再利用待ちと未返却を区別する
    add_test(NAME Cue.Editor.MemoryPlay COMMAND CueEditorEmbeddedPlayTests
        $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:CuePlayFailureGame> --memory-play)
    set_tests_properties(Cue.Editor.MemoryPlay PROPERTIES TIMEOUT 300)
    # 投影の受け渡しは WARP の描画テストと独立して検証できるようにする
    add_test(NAME Cue.Editor.DecalPlay COMMAND CueEditorEmbeddedPlayTests
        $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:CuePlayFailureGame> --decal-play)
    add_test(NAME Cue.Editor.EffectPlay COMMAND CueEditorEmbeddedPlayTests
        $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:CuePlayFailureGame> --effect-play
        "${PROJECT_SOURCE_DIR}/Samples/RotateCube/Content")
    add_test(NAME Cue.Editor.EmbeddedPlay COMMAND CueEditorEmbeddedPlayTests
        $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:CuePlayFailureGame> $<TARGET_FILE:CuePlayProtocolFixture>)
    # 通常表示と障害系で別の Editor を起動する。障害ごとに PlayHost を作り直し、Editor の継続を確認する
    set_tests_properties(Cue.Editor.EmbeddedPlay PROPERTIES TIMEOUT 300)
    cue_copy_shader_runtime(CueEditorEmbeddedPlayTests)
    cue_copy_editor_fonts(CueEditorEmbeddedPlayTests)

    # 実 Editor の Build Service が Development SDK を参照し、独立した Test Project に成果物を作る
    if(EXISTS "${CMAKE_TOOLCHAIN_FILE}" AND NOT CUE_DISTRIBUTION_BUILD)
        get_filename_component(taskRotateCubeVcpkgRoot "${CMAKE_TOOLCHAIN_FILE}/../../.." ABSOLUTE)
        add_executable(CueRotateCubeIntegrationTests EditorHost/RotateCubeIntegrationTests.cpp)
        target_link_libraries(CueRotateCubeIntegrationTests PRIVATE Cue.EditorHost Cue.Editor
            Cue.ProjectBuild.Windows Cue.Platform.Windows Cue.Foundation.Windows Cue.Renderer.DX12)
        # 通常の Editor と同じ位置にある PlayHost、Shader、Font を利用する
        set_target_properties(CueRotateCubeIntegrationTests PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
        add_dependencies(CueRotateCubeIntegrationTests CueEditorHost CueProjectTool CueGameAppProcessTests)
        foreach(taskMode IN ITEMS Sample CueRuntime CueRuntimeTables CueRuntimeAuthoring)
            add_test(NAME Cue.RotateCube.${taskMode} COMMAND pwsh -NoProfile -NonInteractive -File
                "${CMAKE_CURRENT_SOURCE_DIR}/EditorHost/RotateCubeIntegrationTests.ps1"
                -Mode "${taskMode}" -EngineRoot "${PROJECT_SOURCE_DIR}" -CMake "${CMAKE_COMMAND}"
                -Toolchain "${CMAKE_TOOLCHAIN_FILE}" -VcpkgRoot "${taskRotateCubeVcpkgRoot}"
                -EngineVersion "${CUE_ENGINE_VERSION}" -EditorTest "$<TARGET_FILE:CueRotateCubeIntegrationTests>"
                -ProjectTool "$<TARGET_FILE:CueProjectTool>" -AppTest "$<TARGET_FILE:CueGameAppProcessTests>")
            set_tests_properties(Cue.RotateCube.${taskMode} PROPERTIES LABELS integration TIMEOUT 1200
                RESOURCE_LOCK CueRotateCubeIntegration)
        endforeach()
    endif()

    # 実際に三構成の Game DLL を作り、同一 Host の C ABI / CRT 境界と構成照合を確認する
    add_executable(CueGameConfigurationTests Script/GameConfigurationTests.cpp)
    target_link_libraries(CueGameConfigurationTests PRIVATE Cue.ScriptPlay Cue.Scene)
    add_dependencies(CueGameConfigurationTests CuePlayHost)
    add_test(NAME Cue.Script.GameConfigurations COMMAND "${CMAKE_COMMAND}"
        "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DCUE_TEST_ROOT=${PROJECT_SOURCE_DIR}/out/tests/GameConfiguration"
        "-DCUE_GENERATOR=${CMAKE_GENERATOR}"
        "-DCUE_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
        "-DCUE_PLAY_HOST=$<TARGET_FILE:CuePlayHost>"
        "-DCUE_TEST_EXE=$<TARGET_FILE:CueGameConfigurationTests>"
        -P "${PROJECT_SOURCE_DIR}/Engine/Tests/Script/GameConfigurationBuildTests.cmake")
    set_tests_properties(Cue.Script.GameConfigurations PROPERTIES TIMEOUT 240)
    # Pad の IPC は Sample を選択しない既定 Build でも子 Process で検証する
    add_executable(CueScriptPlayTests Script/ScriptPlayTests.cpp)
    target_link_libraries(CueScriptPlayTests PRIVATE Cue.ScriptPlay Cue.Scene)
    add_dependencies(CueScriptPlayTests CuePlayHost CuePlayFailureGame)
    # 追加 Scene の同一 Object と Script を、通常起動と実際に Debugger 接続した子の双方で確認する
    add_test(NAME Cue.Script.Multiscene COMMAND CueScriptPlayTests --multiscene
        $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:CuePlayFailureGame> "${CMAKE_CURRENT_SOURCE_DIR}/Script/Multiscene")
    set_tests_properties(Cue.Script.Multiscene PROPERTIES TIMEOUT 75)
    add_test(NAME Cue.Script.GamepadPlay COMMAND CueScriptPlayTests --gamepad
        $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:CuePlayFailureGame>)
    set_tests_properties(Cue.Script.GamepadPlay PROPERTIES TIMEOUT 30)
    add_test(NAME Cue.Script.PlayLogs COMMAND CueScriptPlayTests --logs
        $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:CuePlayFailureGame>)
    set_tests_properties(Cue.Script.PlayLogs PROPERTIES TIMEOUT 30)
    add_test(NAME Cue.Script.ViewTimeout COMMAND CueScriptPlayTests --view-timeout
        $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:CuePlayFailureGame>)
    set_tests_properties(Cue.Script.ViewTimeout PROPERTIES TIMEOUT 75)
    # 計測専用の親プロセス。通常開発と製品 App に計測用ゲームを含めない
    if(taskConfiguredProjectId STREQUAL "331a1000-a0b1-4c25-86d9-000000000000" AND TARGET PrefabLoadGame)
        add_executable(CuePrefabLoadPlay EXCLUDE_FROM_ALL Performance/ManagedDisable/Play.cpp)
        target_link_libraries(CuePrefabLoadPlay PRIVATE Cue.ScriptPlay Cue.Scene)
        target_compile_options(CuePrefabLoadPlay PRIVATE /utf-8)
        add_dependencies(CuePrefabLoadPlay CuePlayHost PrefabLoadGame)
    endif()
    # 専用 Project の構成に先立ち、Editor の操作だけで検証用の Scene と Prefab を生成する
    add_executable(CuePrefabWorkflowTests EXCLUDE_FROM_ALL Script/PrefabWorkflowTests.cpp)
    target_link_libraries(CuePrefabWorkflowTests PRIVATE Cue.Editor Cue.ScriptPlay Cue.Platform.Windows
        Cue.Foundation.Windows Threads::Threads)
    target_compile_options(CuePrefabWorkflowTests PRIVATE /utf-8)
    add_dependencies(CuePrefabWorkflowTests CuePlayHost)

    # 制作用 Scene を変更せず、Editor で保存した同じ定義を Play と Cook に渡す
    if(taskConfiguredProjectId STREQUAL "336a1000-a0b1-4c25-86d9-000000000000" AND TARGET TimelineFlightGame)
        get_filename_component(taskFlightRoot "${taskConfiguredProject}" DIRECTORY)
        add_executable(CueTimelineFlightTests EXCLUDE_FROM_ALL Script/TimelineFlightTests.cpp)
        target_link_libraries(CueTimelineFlightTests PRIVATE Cue.Editor Cue.ScriptPlay Cue.Platform.Windows
            Cue.Foundation.Windows Threads::Threads)
        target_compile_options(CueTimelineFlightTests PRIVATE /utf-8)
        add_dependencies(CueTimelineFlightTests CuePlayHost TimelineFlightGame)
        add_test(NAME Cue.Script.TimelineFlight COMMAND CueTimelineFlightTests --play
            "${taskFlightRoot}/Content/Scenes/Flight.cuescene" $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:TimelineFlightGame>)
        set_tests_properties(Cue.Script.TimelineFlight PROPERTIES TIMEOUT 60)
    endif()
    # 同じ保存済み Scene を使い、通常 Play とデバッガー接続 Play の両方で貸出を検証する
    if(taskConfiguredProjectId STREQUAL "330a1000-a0b1-4c25-86d9-000000000000" AND TARGET PrefabPoolGame)
        get_filename_component(taskPoolRoot "${taskConfiguredProject}" DIRECTORY)
        add_dependencies(CueScriptPlayTests PrefabPoolGame)
        add_test(NAME Cue.Script.PrefabPool COMMAND CueScriptPlayTests --prefab-pool
            $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:PrefabPoolGame> "${taskPoolRoot}/Content/Scenes/Pool.cuescene")
        set_tests_properties(Cue.Script.PrefabPool PROPERTIES TIMEOUT 90)
    endif()
    # 移動中のカメラと同じ Tick の照準、命中点、ロックオン表示を実際の Game DLL で検証する
    if(taskConfiguredProjectId STREQUAL "327a1000-a0b1-4c25-86d9-000000000000" AND TARGET CameraAimGame)
        get_filename_component(taskAimRoot "${taskConfiguredProject}" DIRECTORY)
        add_dependencies(CueScriptPlayTests CameraAimGame)
        add_test(NAME Cue.Script.CameraAim COMMAND CueScriptPlayTests --camera-aim
            $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:CameraAimGame> "${taskAimRoot}/Content/Scenes/Aim.cuescene")
        set_tests_properties(Cue.Script.CameraAim PROPERTIES TIMEOUT 90)
    endif()
    # サンプル選択時のみ、実際の Game DLL で Play の値と両 View の画素を検証する
    if(taskConfiguredProjectId STREQUAL "60282bc8-98ab-4d8e-a384-5187bead1e11" AND TARGET MaterialParametersGame)
        get_filename_component(taskMaterialRoot "${taskConfiguredProject}" DIRECTORY)
        add_dependencies(CueScriptPlayTests MaterialParametersGame)
        add_test(NAME Cue.Script.MaterialParameters COMMAND CueScriptPlayTests --material-parameters
            $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:MaterialParametersGame> "${taskMaterialRoot}/Content/Scenes/Glow.cuescene")
        set_tests_properties(Cue.Script.MaterialParameters PROPERTIES TIMEOUT 90)
        if(TARGET CueDX12SceneRendererTests)
            add_dependencies(CueDX12SceneRendererTests CuePlayHost MaterialParametersGame)
            add_test(NAME Cue.Renderer.DX12.MaterialPlay COMMAND CueDX12SceneRendererTests --material-play
                $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:MaterialParametersGame> "${taskConfiguredProject}")
            add_test(NAME Cue.Renderer.DX12.MaterialSweep COMMAND CueDX12SceneRendererTests --material-play
                $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:MaterialParametersGame> "${taskConfiguredProject}"
                "${taskMaterialRoot}/Content/Scenes/Sweep.cuescene")
            set_tests_properties(Cue.Renderer.DX12.MaterialPlay Cue.Renderer.DX12.MaterialSweep PROPERTIES TIMEOUT 240)
        endif()
    endif()
    if(taskConfiguredProjectId STREQUAL "7f533c49-d416-47ea-98c1-026822b1e6ed" AND TARGET RotateCubeGame)
        add_dependencies(CueScriptPlayTests RotateCubeGame CuePlayProtocolFixture)
        add_test(NAME Cue.Script.Play COMMAND CueScriptPlayTests $<TARGET_FILE:CuePlayHost>
                 $<TARGET_FILE:RotateCubeGame> $<TARGET_FILE:CuePlayFailureGame> $<TARGET_FILE:CuePlayProtocolFixture>)
        set_tests_properties(Cue.Script.Play PROPERTIES TIMEOUT 160)
        add_dependencies(CueScriptDebugPlayTests CuePlayHost RotateCubeGame)
        add_test(NAME Cue.Script.DebugPlay COMMAND CueScriptDebugPlayTests
            $<TARGET_FILE:CuePlayHost> $<TARGET_FILE:RotateCubeGame> "$<CONFIG>")
        set_tests_properties(Cue.Script.DebugPlay PROPERTIES TIMEOUT 60)
    endif()
endif()

# 編集正本・保存の失敗境界を Native UI / GPU から独立して検証する
if(WIN32)
    add_executable(CueEngineInstallationTests Project/EngineInstallationTests.cpp)
    target_link_libraries(CueEngineInstallationTests PRIVATE Cue.EngineInstallation Cue.EngineVersion
        Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.EngineInstallation COMMAND CueEngineInstallationTests)
    add_executable(CueProjectCreatorTests ProjectTools/ProjectCreatorTests.cpp)
    target_link_libraries(CueProjectCreatorTests PRIVATE Cue.ProjectTools Cue.Scene Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.ProjectTools.Create COMMAND CueProjectCreatorTests "${PROJECT_SOURCE_DIR}/Templates")
    add_executable(CueGameWorkspaceTests ProjectTools/GameWorkspaceTests.cpp)
    target_link_libraries(CueGameWorkspaceTests PRIVATE Cue.Project
        Cue.ProjectBuild.Windows Cue.Platform.Windows Cue.Foundation.Windows)
    target_include_directories(CueGameWorkspaceTests PRIVATE
        "${PROJECT_SOURCE_DIR}/Engine/Source/ProjectBuild/Windows/Private")
    add_test(NAME Cue.Project.GameWorkspace COMMAND CueGameWorkspaceTests "${PROJECT_SOURCE_DIR}")
    set_tests_properties(Cue.ProjectTools.Create PROPERTIES TIMEOUT 30)
    add_test(NAME Cue.ProjectTools.CMakeVersion COMMAND "${CMAKE_COMMAND}"
        "-DCUE_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DCUE_FIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/ProjectToolsCMake"
        -P "${PROJECT_SOURCE_DIR}/Engine/Tests/ProjectTools/ProjectVersionCMakeTests.cmake")
    add_test(NAME Cue.ProjectTools.Cli COMMAND pwsh -NoProfile -File
        "${PROJECT_SOURCE_DIR}/Engine/Tests/ProjectTools/ProjectToolCliTests.ps1"
        -Tool "$<TARGET_FILE:CueProjectTool>" -TestRoot "${CMAKE_CURRENT_BINARY_DIR}/ProjectToolCli"
        -EngineVersion "${CUE_ENGINE_VERSION}")
    set_tests_properties(Cue.ProjectTools.Cli PROPERTIES TIMEOUT 30)
    add_test(NAME Cue.Packaging.Contracts COMMAND pwsh -NoProfile -File
        "${PROJECT_SOURCE_DIR}/Tools/Packaging/Scripts/PackageCommonTests.ps1"
        -TestRoot "${CMAKE_CURRENT_BINARY_DIR}/PackageContractTests")
    set_tests_properties(Cue.Packaging.Contracts PROPERTIES TIMEOUT 30)
    # GitHub へ送信せず、署名検証と Release 公開の失敗境界を確認する
    add_test(NAME Cue.Packaging.TaggedRelease COMMAND pwsh -NoProfile -File
        "${PROJECT_SOURCE_DIR}/Tools/Packaging/Scripts/TaggedReleaseTests.ps1"
        -TestRoot "${CMAKE_CURRENT_BINARY_DIR}/TaggedReleaseTests")
    set_tests_properties(Cue.Packaging.TaggedRelease PROPERTIES TIMEOUT 60)
endif()

add_executable(CueEditorApplicationTests Editor/EditorApplicationTests.cpp)
target_link_libraries(CueEditorApplicationTests PRIVATE Cue.Editor Cue.CpuMemory Cue.SceneRuntime)
if(WIN32)
    target_link_libraries(CueEditorApplicationTests PRIVATE Cue.Platform.Windows Cue.Foundation.Windows)
endif()
add_test(NAME Cue.Editor.Application COMMAND CueEditorApplicationTests)
add_executable(CueSceneDocumentTests Editor/SceneDocumentTests.cpp)
target_link_libraries(CueSceneDocumentTests PRIVATE Cue.Editor)
add_test(NAME Cue.Editor.Document COMMAND CueSceneDocumentTests)
add_executable(CueMathEulerTests Math/EulerTests.cpp)
target_link_libraries(CueMathEulerTests PRIVATE Cue.Math)
add_test(NAME Cue.Math.Euler COMMAND CueMathEulerTests)

if(WIN32)
    # Native Close の取消と Object UUID 発行を Dialog 操作なしで検証する
    add_executable(CueEditorUiTests Editor/EditorUiTests.cpp)
    target_link_libraries(CueEditorUiTests PRIVATE Cue.Editor.Ui Cue.SceneRuntime imgui::imgui
        Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Editor.Ui COMMAND CueEditorUiTests)
    add_executable(CueWindowsCloseCancellationTests Platform/WindowsCloseCancellationTests.cpp)
    target_link_libraries(CueWindowsCloseCancellationTests PRIVATE Cue.Platform.Windows)
    add_test(NAME Cue.Platform.Windows.CloseCancellation COMMAND CueWindowsCloseCancellationTests)
    add_executable(CueEditorWindowsServicesTests EditorHost/EditorWindowsServicesTests.cpp)
    target_include_directories(CueEditorWindowsServicesTests PRIVATE "${PROJECT_SOURCE_DIR}/Engine/Source/EditorHost/Private")
    target_link_libraries(CueEditorWindowsServicesTests PRIVATE Cue.EditorHost Cue.Platform.Windows Cue.Foundation.Windows)
    add_test(NAME Cue.Editor.WindowsServices COMMAND CueEditorWindowsServicesTests)
endif()

if(WIN32)
    set(taskShaderTests CueDX12PipelineManagerTests
        CueDX12RaySceneTests
        CueDX12SceneRendererTests
        CueDX12BackendTests CueDX12MainFrameGraphTests CueDX12FrameGraphFramesTests CueDX12SwapChainTests
        CueEditorHostTests CueEditorSceneTests CueImGuiDX12BackendTests CuePerformanceSettingsIntegrationTests CueInputLatencyTests
    )
    if(CUE_BUILD_PERFORMANCE_TOOLS)
        list(APPEND taskShaderTests CueM09FramePacingProbe CueSpikeTimingProbe CueGpuWaitProbe)
    endif()
    cue_copy_shader_runtime(${taskShaderTests})
    # Manager 単独利用も Host 経由も、実行 File 隣の同じ Font 資源を利用する
    set(taskFontTests CueImGuiManagerTests CueImGuiDX12BackendTests CueInputLatencyTests CueDX12MainFrameGraphTests
        CueEditorHostTests CueEditorSceneTests CuePerformanceSettingsIntegrationTests CueHostLoggingTests)
    foreach(taskTarget IN ITEMS CueEditorGameBuildTests CueEditorProjectSwitchTests CueEditorPlayServicesTests
        CueM09FramePacingProbe CueSpikeTimingProbe CueGpuWaitProbe)
        if(TARGET ${taskTarget})
            list(APPEND taskFontTests ${taskTarget})
        endif()
    endforeach()
    cue_copy_editor_fonts(${taskFontTests})
endif()
