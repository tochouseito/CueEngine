#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <stop_token>
#include <string_view>
#include <vector>

#include <Foundation/Result.h>
#include <Scene/Scene.h>

namespace cue
{
class AssetId;
class ResourceManager;
struct PrefabResource;

/// @brief .cueprefab v1 の検証済み定義を所有する。実行中の Entity や World は借用しない
/// Transform、Camera、Mesh、Material と同一 Prefab 内の親参照を定義できる
class Prefab final
{
  public:
    /// @brief UTF-8 の定義を解析し、Object ID と親参照の存在、親参照の循環を検証する
    [[nodiscard]] static Result<Prefab> parse(std::string_view a_text);

    /// @brief I/O 済みの本文を解釈し、ID と直接依存が索引と一致する場合だけ公開する
    [[nodiscard]] static Result<Prefab> parse_resource(const PrefabResource &a_resource);

    /// @brief 型付き Asset ID の読込を待ち、World への変更とは独立した所有値を返す
    [[nodiscard]] static Result<Prefab> load(ResourceManager &a_assets, const AssetId &a_id,
                                            std::stop_token a_stop = {});

    /// @brief Scene と共通の Object 定義を借用する。sceneId は Prefab の永続 ID
    [[nodiscard]] const Scene &objects() const noexcept;

    /// @brief Object ごとの親の定義順を借用する。親参照がなければ空の Span を返す
    [[nodiscard]] std::span<const std::optional<std::size_t>> parents() const noexcept;

  private:
    /// @brief 共通 Component と検証済みリンクの所有権を受け取る
    Prefab(Scene a_objects, std::vector<std::optional<std::size_t>> a_parents);

    Scene m_objects;
    std::vector<std::optional<std::size_t>> m_parents;
};
} // namespace cue
