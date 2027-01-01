#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Result.h>
#include <Scene/Scene.h>

namespace cue
{
class AssetId;
class ResourceManager;
struct PrefabResource;

/// @brief 検証済みの原本だけを基準にできる。本文と ID は版の寿命まで任意 Thread で読み取り専用
class PrefabRevision final
{
  public:
    /// @brief Scene 上の参照 ID と照合する
    [[nodiscard]] const std::string &id() const noexcept { return m_id; }
    /// @brief 配置 ID を発行する前の正規化済み本文を借用する
    [[nodiscard]] const std::string &text() const noexcept { return m_text; }

  private:
    friend class Prefab;
    /// @brief 不正な本文を直接 Scene に持ち込めないよう、生成元を Prefab に限定する
    PrefabRevision(std::string a_id, std::string a_text);
    std::string m_id;
    std::string m_text;
};

/// @brief 検証済みの配置元が持つ単一 Component の種類を所有値で返す。入力を変更せず任意 Thread で利用できる
[[nodiscard]] std::vector<PrefabComponentKind> prefab_component_kinds(const SceneObjectDescriptor &a_object);

/// @brief .cueprefab v1〜v21 の検証済み定義を所有する。実行中の Entity や World は借用しない
/// Script は v2、物理は v3、点光源は v4、音源は v5、Effect は v13 以上で定義できる
class Prefab final
{
  public:
    /// @brief 配置情報を除去して独立した定義を作る。実行用と差分比較用に使う
    [[nodiscard]] static Result<Prefab> create(SceneDescriptor a_descriptor);
    /// @brief 直下の配置とその基準値を保持した編集用の定義を作る。保存前に依存先も検証する
    [[nodiscard]] static Result<Prefab> compose(SceneDescriptor a_descriptor);
    /// @brief 基準値と Cook 済みの本文に別の基準値を挿入できないよう再帰を禁止する
    [[nodiscard]] static Result<Prefab> parse_snapshot(std::string_view a_text);
    /// @brief 編集中の定義が直下の配置を含むかを返す
    [[nodiscard]] bool has_nested() const noexcept;
    /// @brief UTF-8 の定義を解析し、Object ID と親参照の存在、親参照の循環を検証する
    [[nodiscard]] static Result<Prefab> parse(std::string_view a_text);
    /// @brief .cueprefab の本文を上限付きで読んで検証する
    [[nodiscard]] static Result<Prefab> load(IFileSystem &a_files, const Path &a_file);

    /// @brief I/O 済みの本文を解釈し、ID と直接依存が索引と一致する場合だけ公開する
    [[nodiscard]] static Result<Prefab> parse_resource(const PrefabResource &a_resource);

    /// @brief 型付き Asset ID の読込を待ち、World への変更とは独立した所有値を返す
    [[nodiscard]] static Result<Prefab> load(ResourceManager &a_assets, const AssetId &a_id,
                                            std::stop_token a_stop = {});

    /// @brief Scene と共通の Object 定義を借用する。sceneId は Prefab の永続 ID
    [[nodiscard]] const Scene &objects() const noexcept;

    /// @brief Object ごとの親の定義順を借用する。親参照がなければ空の Span を返す
    [[nodiscard]] std::span<const std::optional<std::size_t>> parents() const noexcept;
    /// @brief 最新の .cueprefab 形式の UTF-8 を返す。File の公開は呼出側が行う
    [[nodiscard]] Result<std::string> serialize() const;

    /// @brief 変更検出に使う版を作る。原本の寿命に依存せず、失敗時は原本を変更しない
    [[nodiscard]] Result<std::shared_ptr<const PrefabRevision>> capture_revision() const;

  private:
    /// @brief 共通の Object 定義と検証済みリンクの所有権を受け取る
    explicit Prefab(Scene a_objects);

    Scene m_objects;
};
} // namespace cue
