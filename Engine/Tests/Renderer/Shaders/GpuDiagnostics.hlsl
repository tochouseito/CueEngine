#include "../../../Shader/Hlsl/GpuDiagnostics.hlsli"

RWByteAddressBuffer g_diagnostics : register(u0);

// 順番と上限を検証しやすいよう、一つの Thread で書き込みを行う
[numthreads(1, 1, 1)]
void cs_main(uint3 a_thread : SV_DispatchThreadID)
{
    cue_gpu_assert(g_diagnostics, true, 99, a_thread, 0);
    cue_gpu_printf(g_diagnostics, 100, a_thread, uint3(11, 22, 33));
    cue_gpu_assert(g_diagnostics, false, 101, a_thread, uint3(44, 55, 66));
    for (uint i = 0; i < 17; ++i)
    {
        cue_gpu_printf(g_diagnostics, 102 + i, a_thread, 0);
    }
}
