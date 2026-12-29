#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <Foundation/Result.h>
#include <RenderData/MaterialProgram.h>

namespace cue
{
inline constexpr std::uint32_t k_maxMaterialFunctions = 8;
inline constexpr std::uint32_t k_maxMaterialNameBytes = 64;
inline constexpr std::uint32_t k_maxMaterialAssetBytes = 64 * 1024;

/// @brief 接続は同じグラフ内の添字。並び順に依存せず、保存前にトポロジカル順へ変換する
struct MaterialNode final
{
    MaterialOperation op = MaterialOperation::Constant;
    std::array<std::uint32_t, 3> inputs{k_noMaterialInput, k_noMaterialInput, k_noMaterialInput};
    std::array<float, 4> value{};
    std::uint32_t width = 1;
    // Texture のマップ、Channel の成分、関数の仮引数、呼び出す関数のいずれかの番号
    std::uint32_t slot = 0;
    std::string name;
    std::array<float, 2> position{};

    /// @brief 編集内容と表示位置を比較する
    [[nodiscard]] constexpr bool operator==(const MaterialNode &) const noexcept = default;
};

/// @brief Material 内で共有する式。仮引数は最大三つで、再帰呼び出しは許可しない
struct MaterialFunction final
{
    std::string name;
    std::vector<MaterialNode> nodes;
    std::uint32_t output = k_noMaterialInput;

    /// @brief 同名でも編集内容が異なる関数を区別する
    [[nodiscard]] constexpr bool operator==(const MaterialFunction &) const noexcept = default;
};

/// @brief コピー元のパラメーターを保ったまま、インスタンス別に値だけ変更する
struct MaterialOverride final
{
    std::string name;
    std::array<float, 4> value{};

    /// @brief インスタンスの上書きと既定値を区別する
    [[nodiscard]] constexpr bool operator==(const MaterialOverride &) const noexcept = default;
};

struct MaterialGraph final
{
    std::vector<MaterialNode> nodes;
    std::array<std::uint32_t, 4> outputs{k_noMaterialInput, k_noMaterialInput, k_noMaterialInput, k_noMaterialInput};
    std::vector<MaterialFunction> functions;
    std::vector<MaterialOverride> overrides;
    // 未接続なら従来どおり Base Color Texture の Alpha を使う
    std::uint32_t opacity = k_noMaterialInput;

    /// @brief 保存対象と編集内容を比較する
    [[nodiscard]] constexpr bool operator==(const MaterialGraph &) const noexcept = default;
};

struct MaterialGraphDiagnostic final
{
    std::uint32_t function = k_noMaterialInput;
    std::uint32_t node = k_noMaterialInput;
    std::string message;
};

/// @brief 参照・型・循環・展開後の容量を検証し、Editor と製品 App で共通の所有命令列を返す
/// 同一データを読み取り並行実行できる。診断は呼び出しごとに初期化し、失敗時に最初の問題を示す
[[nodiscard]] Result<MaterialProgram> compile_material_graph(const MaterialGraph &a_graph,
                                                            MaterialGraphDiagnostic *a_diagnostic = nullptr);

/// @brief グラフの Texture ノードに、対応するスロットの画像が割り当てられていることを検査する
[[nodiscard]] Result<void> validate_material_graph_maps(const MaterialGraph &a_graph,
                                                        const std::array<bool, 7> &a_assigned,
                                                        MaterialGraphDiagnostic *a_diagnostic = nullptr);

/// @brief 同じ命令列を Cook 検証用の Pixel Shader に展開する。未検証の名前や式を挿入しない
[[nodiscard]] Result<std::string> generate_material_hlsl(const MaterialGraph &a_graph);
} // namespace cue
