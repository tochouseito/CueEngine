#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace cue
{
// 固定長の GPU 命令と先行ノード参照により、パラメーター差のための PSO を作らない
inline constexpr std::uint32_t k_maxMaterialInstructions = 32;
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
    FunctionCall,
    // 保存済みの編集用ノードの番号を維持し、21 以降は再び GPU 命令として使用する
    SmoothStep,
    Power,
    Panner,
    Rotator,
    UVTransform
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

/// @brief 展開後に出力から到達できる公開定数。名前と成分数は CPU の照合だけに使う
struct MaterialParameterBinding final
{
    std::string name;
    std::uint32_t width = 0;
    std::uint32_t instruction = 0;

    bool operator==(const MaterialParameterBinding &) const = default;
};

/// @brief 保存値に触れず、特定の描画スロットにだけ適用する実行時の値
struct MaterialParameterValue final
{
    std::string slotId;
    std::string materialId;
    std::string name;
    std::uint32_t width = 0;
    std::array<float, 4> value{};
};

struct MaterialProgram final
{
    std::uint32_t count = 0;
    std::uint32_t graphId = 0;
    // Base Color、Metallic、Roughness、Emission の順。未接続の出力は従来の表面値を残す
    std::array<std::uint32_t, 4> outputs{k_noMaterialInput, k_noMaterialInput, k_noMaterialInput, k_noMaterialInput};
    std::array<MaterialInstruction, k_maxMaterialInstructions> instructions{};
    std::vector<MaterialParameterBinding> parameters;
    // 旧 4 出力と区別する。影と選択ではこの命令まで実行すれば被覆率が確定する
    std::uint32_t opacity = k_noMaterialInput;

    /// @brief 同一グラフのパラメーター差も転送対象に含める
    [[nodiscard]] constexpr bool operator==(const MaterialProgram &) const noexcept = default;
};

/// @brief 外部から直接構築された命令列でも、未初期化レジスターや範囲外の Map 参照を GPU に渡さない
[[nodiscard]] inline bool is_valid_material_program(const MaterialProgram &a_program) noexcept
{
    if (a_program.count > k_maxMaterialInstructions || a_program.parameters.size() > a_program.count)
    {
        return false;
    }
    std::array<bool, k_maxMaterialInstructions> assigned{};
    for (const auto &binding : a_program.parameters)
    {
        if (binding.name.empty() || binding.width < 1 || binding.width > 4 ||
            binding.instruction >= a_program.count || assigned[binding.instruction] ||
            a_program.instructions[binding.instruction].op != MaterialOperation::Constant)
        {
            return false;
        }
        assigned[binding.instruction] = true;
    }
    if (a_program.opacity != k_noMaterialInput && a_program.opacity >= a_program.count)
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
        // 光源とカメラで同じ輪郭を得るため、被覆率の計算には視点や頂点属性に依存する命令を含めない
        if (a_program.opacity != k_noMaterialInput && i <= a_program.opacity &&
            (op == WorldNormal || op == WorldPosition || op == Fresnel))
        {
            return false;
        }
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
        case SmoothStep:
        case Panner:
        case Rotator:
        case UVTransform:
        case Lerp:
            if (c >= i)
            {
                return false;
            }
            [[fallthrough]];
        case Power:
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
