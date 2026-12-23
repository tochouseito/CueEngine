#pragma once

#include <compare>
#include <string>
#include <string_view>

#include <Foundation/Result.h>

namespace cue
{
enum class AssetKind
{
    Texture,
    Material,
    Model,
    Scene,
    Shader,
    Prefab,
    Table,
    Audio,
    Effect,
    Font,
    Video,
};

/// @brief 永続 ID と期待する Asset の種類を組み合わせた検索キー
/// 元の表記を所有し、Project の UUID と登録済みの組み込み ID を維持する
class AssetId final
{
  public:
    /// @brief 保存済みの表記を変更せずに検索キーを作る
    [[nodiscard]] static Result<AssetId> parse(std::string_view a_text, AssetKind a_kind);

    /// @brief AssetId が生存し Move されるまで永続 ID を借用する
    [[nodiscard]] const std::string &text() const noexcept;

    /// @brief 読み込み先が一致させる Asset の種類を返す
    [[nodiscard]] AssetKind kind() const noexcept;

    /// @brief Engine が提供する ID で、Pack 内の読み取り範囲を必要としないか調べる
    [[nodiscard]] bool is_builtin() const noexcept;

    /// @brief 順序付きの検索キーとして ID 表記と種類を比較する
    [[nodiscard]] auto operator<=>(const AssetId &) const = default;

  private:
    /// @brief 確認済みの表記と種類を所有する
    AssetId(std::string_view a_text, AssetKind a_kind);

    std::string m_text;
    AssetKind m_kind;
};
} // namespace cue
