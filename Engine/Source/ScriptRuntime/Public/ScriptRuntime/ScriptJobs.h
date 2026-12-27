#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include <ScriptData/ScriptData.h>

namespace cue
{
class JobSystem;

/// @brief 解決が終わるまで変更しない保存設定と型。型未登録は通常の逐次処理と同じエラーになる
struct ScriptBindingInput final
{
    const ScriptDescriptor *saved = nullptr;
    const ScriptTypeDescriptor *type = nullptr;
};

/// @brief 不変の入力範囲、専用の出力範囲、先に完了する宣言の添字を指定する
/// 入力範囲は重複できる。入力と同数の出力は各要素をちょうど一度だけ書く
struct ScriptBindingJob final
{
    std::size_t readBegin = 0;
    std::size_t writeBegin = 0;
    std::size_t count = 0;
    std::span<const std::size_t> dependencies;
};

/// @brief 全宣言を検証してから保存値と既定値を解決する。全 Job の回収後、成功時だけ結果を返す
/// 引数と参照先は呼出中だけ借用する。JobSystem 未指定時は宣言順の逐次処理を行う
[[nodiscard]] Result<std::vector<ScriptDescriptor>> resolve_script_bindings(
    std::span<const ScriptBindingInput> a_inputs, std::span<const ScriptBindingJob> a_plan, JobSystem *a_jobs = nullptr);
} // namespace cue
