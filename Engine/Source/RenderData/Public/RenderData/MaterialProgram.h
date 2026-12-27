#pragma once

#include <array>
#include <cmath>
#include <cstdint>

namespace cue
{
// 固定長の GPU 命令と先行ノード参照により、パラメーター差のための PSO を作らない
inline constexpr std::uint32_t k_maxMaterialInstructions = 16;
inline constexpr std::uint32_t k_noMaterialInput = 0xffffffffu;

enum class MaterialOperation : std::uint32_t
{
    Constant = 0,
    Texture,
    UV,
    Time,
    WorldPosition,
    WorldNormal,
    Add,
    Subtract,
    Multiply,
    Lerp,
    Saturate,
    Sin,
    OneMinus,
    Abs,
    Frac,
    Dot3,
    Channel,
    Fresnel,
    // 以下は編集時のみ存在し、変換時に定数と通常の命令へ展開する
    Parameter,
    FunctionInput,
    FunctionCall
};

struct MaterialInstruction final
{
    MaterialOperation op = MaterialOperation::Constant;
    std::uint32_t a = 0;
    std::uint32_t b = 0;
    std::uint32_t c = 0;
    std::array<float, 4> value{};

    /// @brief 転送済みの命令との比較に使う
    [[nodiscard]] constexpr bool operator==(const MaterialInstruction &) const noexcept = default;
};
static_assert(sizeof(MaterialInstruction) == 32);

struct MaterialProgram final
{
    std::uint32_t count = 0;
    std::uint32_t graphId = 0;
    // Base Color、Metallic、Roughness、Emission の順。未接続の出力は従来の表面値を残す
    std::array<std::uint32_t, 4> outputs{k_noMaterialInput, k_noMaterialInput, k_noMaterialInput, k_noMaterialInput};
    std::array<MaterialInstruction, k_maxMaterialInstructions> instructions{};

    /// @brief 同一グラフのパラメーター差も転送対象に含める
    [[nodiscard]] constexpr bool operator==(const MaterialProgram &) const noexcept = default;
};

/// @brief 外部から直接構築された命令列でも、未初期化レジスターや範囲外の Map 参照を GPU に渡さない
[[nodiscard]] inline bool is_valid_material_program(const MaterialProgram &a_program) noexcept
{
    if (a_program.count > k_maxMaterialInstructions)
    {
        return false;
    }
    for (const auto output : a_program.outputs)
    {
        if (output != k_noMaterialInput && output >= a_program.count)
        {
            return false;
        }
    }
    for (std::uint32_t i = 0; i < a_program.count; ++i)
    {
        const auto &[op, a, b, c, value] = a_program.instructions[i];
        for (const auto component : value)
        {
            if (!std::isfinite(component))
            {
                return false;
            }
        }
        using enum MaterialOperation;
        switch (op)
        {
        case Constant:
        case UV:
        case Time:
        case WorldPosition:
        case WorldNormal:
        case Fresnel:
            break;
        case Texture:
            if (a >= 7 || (b != k_noMaterialInput && b >= i))
            {
                return false;
            }
            break;
        case Channel:
            if (b >= 4)
            {
                return false;
            }
            [[fallthrough]];
        case Saturate:
        case Sin:
        case OneMinus:
        case Abs:
        case Frac:
            if (a >= i)
            {
                return false;
            }
            break;
        case Lerp:
            if (c >= i)
            {
                return false;
            }
            [[fallthrough]];
        case Add:
        case Subtract:
        case Multiply:
        case Dot3:
            if (a >= i || b >= i)
            {
                return false;
            }
            break;
        default:
            return false;
        }
    }
    return true;
}
} // namespace cue
