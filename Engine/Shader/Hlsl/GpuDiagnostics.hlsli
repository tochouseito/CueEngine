#ifndef CUE_GPU_DIAGNOSTICS
#define CUE_GPU_DIAGNOSTICS

// Root UAV は利用する Shader が宣言する。先頭は要求総数、以降は 16 件まで記録する
// printf の書式 ID と生の値を転送し、文字列整形は GPU 完了後に CPU で行う
void cue_gpu_record(RWByteAddressBuffer a_buffer, uint a_kind, uint a_code, uint3 a_thread, uint3 a_values)
{
    uint slot;
    a_buffer.InterlockedAdd(0, 1, slot);
    if (slot < 16)
    {
        const uint address = 16 + slot * 32;
        a_buffer.Store4(address, uint4(a_kind, a_code, a_thread.xy));
        a_buffer.Store4(address + 16, uint4(a_thread.z, a_values));
    }
}

// float 値は asuint で渡せばビット列を保持できる
void cue_gpu_printf(RWByteAddressBuffer a_buffer, uint a_code, uint3 a_thread, uint3 a_values)
{
    cue_gpu_record(a_buffer, 0, a_code, a_thread, a_values);
}

// 検証失敗を通知しても Dispatch 全体は中断しない。必要な場合は呼出側で分岐する
void cue_gpu_assert(RWByteAddressBuffer a_buffer, bool a_condition, uint a_code, uint3 a_thread, uint3 a_values)
{
    if (!a_condition)
    {
        cue_gpu_record(a_buffer, 1, a_code, a_thread, a_values);
    }
}
#endif
