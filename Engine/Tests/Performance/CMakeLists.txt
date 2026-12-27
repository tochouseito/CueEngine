# 再利用できる手動 Tool だけを定義し、長時間の計測を通常 CTest へ登録しない
add_executable(CueImGuiDescriptorLookupProbe ImGuiDescriptorLookupProbe.cpp)
set(taskPerformanceTargets CueImGuiDescriptorLookupProbe)

if(WIN32)
    add_executable(CueWorldQueryTimingProbe WorldQueryTimingProbe.cpp)
    add_executable(CueWorldQueryVectorTimingProbe EXCLUDE_FROM_ALL WorldQueryTimingProbe.cpp)
    target_compile_definitions(CueWorldQueryVectorTimingProbe PRIVATE CUE_ECS_BENCH_VECTOR)
    foreach(taskEcsProbe IN ITEMS CueWorldQueryTimingProbe CueWorldQueryVectorTimingProbe)
        target_link_libraries(${taskEcsProbe} PRIVATE Cue.SceneRuntime Cue.Jobs Cue.Memory Cue.Profiler Cue.Platform.Windows)
        target_compile_definitions(${taskEcsProbe} PRIVATE "CUE_ECS_BENCH_CONFIG=\"$<CONFIG>\"")
        if(TARGET Cue.TracyXClient)
            target_link_libraries(${taskEcsProbe} PRIVATE "$<$<CONFIG:Debug,Development>:Cue.TracyXClient>")
            target_compile_definitions(${taskEcsProbe} PRIVATE "$<$<CONFIG:Debug,Development>:CUE_ECS_BENCH_TRACY>")
        endif()
        list(APPEND taskPerformanceTargets ${taskEcsProbe})
    endforeach()

    add_executable(CueGpuWaitProbe GpuWaitProbe.cpp)
    target_link_libraries(CueGpuWaitProbe PRIVATE Cue.EditorHost user32)
    list(APPEND taskPerformanceTargets CueGpuWaitProbe)

    add_executable(CueM09FramePacingProbe M09FramePacingProbe.cpp)
    target_link_libraries(CueM09FramePacingProbe PRIVATE Cue.EditorHost imgui::imgui)

    add_executable(CueSpikeTimingProbe SpikeTimingProbe.cpp)
    target_link_libraries(CueSpikeTimingProbe PRIVATE Cue.EditorHost Cue.Renderer.DX12 imgui::imgui user32 advapi32)

    add_executable(CueSpikeEtwExport SpikeEtwExport.cpp)
    target_link_libraries(CueSpikeEtwExport PRIVATE Cue.Foundation advapi32 tdh)

    add_executable(CueFrameControllerTimingProbe FrameControllerTimingProbe.cpp)
    target_link_libraries(CueFrameControllerTimingProbe PRIVATE Cue.Runtime.Frame Cue.Platform.Windows user32)

    add_executable(CueRenderOptimizationProbe RenderOptimizationProbe.cpp)
    target_link_libraries(CueRenderOptimizationProbe PRIVATE Cue.Editor Cue.WindowsHost Cue.Renderer.DX12
        Cue.Foundation.Windows Cue.Platform.Windows Cue.Profiler Cue.Project)
    target_compile_definitions(CueRenderOptimizationProbe PRIVATE CUE_REPOSITORY_ROOT="${PROJECT_SOURCE_DIR}")
    cue_copy_shader_runtime(CueRenderOptimizationProbe)

    list(APPEND taskPerformanceTargets CueM09FramePacingProbe CueSpikeTimingProbe CueSpikeEtwExport
        CueFrameControllerTimingProbe CueRenderOptimizationProbe)
    if(TARGET Cue.TracyXClient)
        # 実際の Script と同じ回収境界を計測し、TracyX への依存はプローブ内に限定する
        add_executable(CueManagedGcProbe EXCLUDE_FROM_ALL ManagedGcProbe.cpp)
        target_link_libraries(CueManagedGcProbe PRIVATE Cue.Memory Cue.TracyXClient)
        # 同じ試験コードをユーザー定義型でも実行して、確保・参照追跡・ページ返却を比較する
        add_executable(CueManagedObjectProbe EXCLUDE_FROM_ALL ManagedGcProbe.cpp)
        target_compile_definitions(CueManagedObjectProbe PRIVATE CUE_MANAGED_OBJECT_PROBE)
        target_link_libraries(CueManagedObjectProbe PRIVATE Cue.Memory Cue.TracyXClient)
        list(APPEND taskPerformanceTargets CueManagedGcProbe CueManagedObjectProbe)
        # 生成された Script の計測境界を接続・切断し、同じ負荷で比較する
        add_executable(CueScriptProfileProbe EXCLUDE_FROM_ALL ScriptProfileProbe.cpp)
        target_link_libraries(CueScriptProfileProbe PRIVATE Cue.Memory Cue.Script Cue.Profiler.Zones Cue.TracyXClient)
        target_compile_definitions(CueScriptProfileProbe PRIVATE CUE_PROFILE_ZONES=1)
        list(APPEND taskPerformanceTargets CueScriptProfileProbe)

        add_executable(CueCpuBudgetTimingProbe EXCLUDE_FROM_ALL CpuBudgetTimingProbe.cpp)
        target_link_libraries(CueCpuBudgetTimingProbe PRIVATE Cue.Runtime Cue.Jobs Cue.Platform.Windows
            Cue.CpuMemory Cue.Profiler Cue.TracyXClient)
        list(APPEND taskPerformanceTargets CueCpuBudgetTimingProbe)

        add_executable(CueNativeScriptTimingProbe NativeScriptTimingProbe.cpp)
        target_link_libraries(CueNativeScriptTimingProbe PRIVATE Cue.SceneRuntime Cue.ScriptRuntime.Windows
            Cue.Platform.Windows Cue.Foundation.Windows Cue.TracyXClient)
        target_compile_definitions(CueNativeScriptTimingProbe PRIVATE "$<$<CONFIG:Debug,Development>:CUE_SCRIPT_CPU_PROBE>")
        list(APPEND taskPerformanceTargets CueNativeScriptTimingProbe)
    endif()
endif()

foreach(taskTarget IN LISTS taskPerformanceTargets)
    target_compile_features(${taskTarget} PRIVATE cxx_std_20)
    # 既存の解析 Script が参照する実行 File の配置を維持する
    set_target_properties(${taskTarget} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Engine/Tests/$<CONFIG>")
    if(MSVC)
        target_compile_options(${taskTarget} PRIVATE /utf-8
            $<$<CONFIG:Development>:/O2>
            $<$<CONFIG:Development>:/Zi>)
    endif()
endforeach()
