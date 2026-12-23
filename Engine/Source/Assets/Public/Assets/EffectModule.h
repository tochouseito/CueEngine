#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Foundation/Result.h>

namespace cue
{
class IFileSystem;
class Path;
/// @brief 記録する番号はファイル仕様の一部。Particle 系だけが寿命に沿った GPU 曲線を出力する
enum class EffectTarget : std::uint32_t
{
    Size, Speed, Gravity, Spread, Drag, Noise, Attractor, Emissive, Length, Radius, Spin,
    Red, Green, Blue, Alpha, PositionX, PositionY, PositionZ, RotationX, RotationY, RotationZ,
    Intensity, Range, ParticleSize, ParticleRed, ParticleGreen, ParticleBlue, ParticleAlpha, Count
};

enum class EffectOperation : std::uint32_t { Set, Add, Multiply };
enum class EffectSource : std::uint32_t { Constant, Random, Curve, Parameter, Graph, RandomCurves };
/// @brief 既存のモジュールは Auto として読み、出力先に従って従来の時刻で評価する
enum class EffectStage : std::uint32_t
{
    Auto,
    EffectSpawn,
    EffectUpdate,
    EmitterSpawn,
    EmitterUpdate,
    ParticleSpawn,
    ParticleUpdate,
    ParticleDeath,
    Renderer,
    Count
};

/// @brief 親の遅延やループでずれる時計と個々の粒子の寿命を分離する。Age は 0～1
struct EffectClock final
{
    float effectTime = 0;
    float effectAge = 0;
    float emitterTime = 0;
    float emitterAge = 0;
    float particleLifetime = 0;
};

enum class EffectMath : std::uint32_t
{
    Number,
    Time,
    NormalizedAge,
    Parameter,
    Random,
    Add,
    Subtract,
    Multiply,
    Divide,
    Sine,
    Cosine,
    Abs,
    Min,
    Max,
    Saturate,
    Smoothstep,
    Noise,
    Float2,
    Float3,
    Float4,
    X,
    Y,
    Z,
    W,
    Append,
    Less,
    Select,
    Count
};

struct EffectKey final
{
    float time = 0;
    float value = 1;
    float upper = 1;

    /// @brief 編集履歴と比較する
    bool operator==(const EffectKey &) const = default;
};

/// @brief 入力は手前のノード番号だけを参照する。ベクトル定数の先頭成分は旧形式の値と共用する
struct EffectExpression final
{
    EffectMath op = EffectMath::Number;
    std::uint32_t left = 0;
    std::uint32_t right = 0;
    float value = 1;
    std::array<float, 3> yzw{};
    std::uint32_t third = 0;

    /// @brief 編集履歴と比較する
    bool operator==(const EffectExpression &) const = default;
};

/// @brief 一つのグラフの任意の出力成分を同じ段階のプロパティに割り当てる
struct EffectOutput final
{
    EffectTarget target = EffectTarget::Size;
    std::uint32_t node = 0;
    std::uint32_t component = 0;

    /// @brief 編集履歴と比較する
    bool operator==(const EffectOutput &) const = default;
};

inline constexpr std::size_t k_maxEffectModules = 48;
inline constexpr std::size_t k_maxEffectKeys = 32;
inline constexpr std::size_t k_maxEffectExpressions = 32;

struct EffectModule final
{
    EffectTarget target = EffectTarget::Size;
    EffectOperation operation = EffectOperation::Multiply;
    EffectSource source = EffectSource::Constant;
    bool isEnabled = true;
    float value = 1;
    float upper = 1;
    std::string parameter;
    std::vector<EffectKey> keys;
    std::vector<EffectExpression> graph;
    EffectStage stage = EffectStage::Auto;
    // 未指定は末尾の X を target に出力する。明示時は先頭が target と一致する
    std::vector<EffectOutput> outputs;

    /// @brief 編集履歴と比較する
    bool operator==(const EffectModule &) const = default;
};

using EffectParameters = std::span<const std::pair<std::string, float>>;

/// @brief 旧形式では粒子の寿命と放出元の時刻を出力先で区別していた
[[nodiscard]] constexpr EffectStage effect_stage(const EffectModule &a_module) noexcept
{
    if (a_module.stage != EffectStage::Auto)
    {
        return a_module.stage;
    }
    return a_module.target >= EffectTarget::ParticleSize ? EffectStage::ParticleUpdate : EffectStage::EmitterUpdate;
}

/// @brief 粒子ごとの書き込みと放出元の設定を混在させない
[[nodiscard]] constexpr bool supports_effect_stage(EffectStage a_stage, EffectTarget a_target) noexcept
{
    if (a_target >= EffectTarget::Count || a_stage >= EffectStage::Count)
    {
        return false;
    }
    const bool particle = a_stage >= EffectStage::ParticleSpawn && a_stage <= EffectStage::ParticleDeath;
    return a_stage == EffectStage::Auto || particle == (a_target >= EffectTarget::ParticleSize);
}

/// @brief 検証済みモジュールを段ごとに安定整列した添字。先頭の入力件数だけが有効
[[nodiscard]] std::array<std::size_t, k_maxEffectModules> effect_module_order(
    std::span<const EffectModule> a_modules) noexcept;

/// @brief 式に必要な接続数を返す。未定義の演算は検証時に拒否する
[[nodiscard]] constexpr unsigned effect_input_count(EffectMath a_op) noexcept
{
    if (a_op <= EffectMath::Random || (a_op >= EffectMath::Float2 && a_op <= EffectMath::Float4))
    {
        return 0;
    }
    if (a_op == EffectMath::Select)
    {
        return 3;
    }
    return (a_op >= EffectMath::Add && a_op <= EffectMath::Divide) || a_op == EffectMath::Min ||
                   a_op == EffectMath::Max || a_op == EffectMath::Append || a_op == EffectMath::Less
               ? 2u
               : 1u;
}

/// @brief 厳密に型が整合する場合はノードごとの成分数、不正な入力なら空を返す
[[nodiscard]] std::optional<std::array<unsigned, k_maxEffectExpressions>> effect_graph_widths(
    std::span<const EffectExpression> a_graph) noexcept;

/// @brief 明示的な出力がないグラフとグラフ以外の入力は単一出力
[[nodiscard]] inline std::size_t effect_output_count(const EffectModule &a_module) noexcept
{
    return a_module.source == EffectSource::Graph && !a_module.outputs.empty() ? a_module.outputs.size() : 1;
}

/// @brief 有効な出力番号に対応するプロパティを返す
[[nodiscard]] inline EffectTarget effect_output_target(const EffectModule &a_module, std::size_t a_output) noexcept
{
    if (a_output >= effect_output_count(a_module))
    {
        return EffectTarget::Count;
    }
    return a_module.source == EffectSource::Graph && !a_module.outputs.empty() ? a_module.outputs[a_output].target
                                                                               : a_module.target;
}

/// @brief Asset・再利用モジュールの共通検証。各入力は呼び出し中だけ借用する
[[nodiscard]] bool is_valid_effect_modules(std::span<const EffectModule> a_modules) noexcept;
/// @brief 保存用の一行へ変換する。検証済み入力に対して使う
[[nodiscard]] std::string serialize_effect_modules(std::span<const EffectModule> a_modules);
/// @brief 参照範囲・演算・曲線の順番を検証し、失敗時は途中の命令を公開しない
[[nodiscard]] Result<std::vector<EffectModule>> parse_effect_modules(std::string_view a_text);
/// @brief 編集用のスタックを検証して新規ファイルに保存する。既存ファイルは変更しない
[[nodiscard]] Result<void> save_effect_module_library(IFileSystem &a_files, const Path &a_path,
                                                      std::span<const EffectModule> a_modules);
/// @brief 検証済みのスタックの一段を割り当てなしで評価する。時刻と Seed が同じなら結果も一致する
[[nodiscard]] float evaluate_effect_module(const EffectModule &a_module, float a_time, float a_age,
                                           std::uint32_t a_seed, EffectParameters a_parameters,
                                           std::size_t a_output = 0) noexcept;
/// @brief フレーム間状態を持たずに指定時刻を再現する。無効な段や消滅前の Death は出力を変更しない
[[nodiscard]] std::optional<float> evaluate_effect_stage(const EffectModule &a_module, const EffectClock &a_clock,
                                                         float a_particleAge, std::uint32_t a_seed,
                                                         EffectParameters a_parameters,
                                                         std::size_t a_output = 0) noexcept;

/// @brief 粒子グラフと同じ順序で色と大きさの倍率を更新する HLSL を生成する。対象なしは空文字列
/// @details 入力は生成時のみ借用する。不正な式はソースを公開せず失敗し、外部名は本文に含めない
[[nodiscard]] Result<std::string> generate_effect_hlsl(std::span<const EffectModule> a_modules,
                                                       EffectParameters a_parameters);
} // namespace cue
