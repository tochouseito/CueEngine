#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Result.h>

namespace cue
{
class IFileSystem;
class Path;

/// @brief Cook が判定した収録状態と直接の参照元。手動指定は自動収録と両立する
struct AssetPackageEntry final
{
    std::string assetId;
    std::uint32_t kind = 0;
    bool isExplicit = false;
    bool isIncluded = false;
    std::string reason;
    std::vector<std::string> referrers;
    std::string path;
};

/// @brief プレビュー時点の一覧を所有する。読込結果は assetId の昇順で、欠落や種類の不一致には指定時の種類を残す
struct AssetPackagePlan final
{
    std::vector<AssetPackageEntry> entries;
};

/// @brief 任意 Thread で再入可能。Texture、Material、Model、Audio、Effect だけを明示収録の対象にする
[[nodiscard]] constexpr bool can_include_asset_kind(std::uint32_t a_kind) noexcept
{
    return a_kind == 1 || a_kind == 2 || a_kind == 3 || a_kind == 8 || a_kind == 9;
}

/// @brief Cook の UTF-8 TSV から末尾の空欄も保持して一覧を復元する
/// 入力は呼出中だけ借用する。任意 Thread で再入可能で、失敗時は部分的な一覧を返さない
[[nodiscard]] Result<AssetPackagePlan> parse_asset_package_plan(std::string_view a_text);

/// @brief 既存の Content 直下で明示収録の指定だけを変更する。変更後はプレビューを再取得する
/// 全引数を呼出中だけ借用し、同じ設定への操作は呼出側で直列化する。再入不可
/// 再読込で指定の差異を検知した場合や公開前の失敗では正本を保つ。比較後の外部書込みは排他しない
[[nodiscard]] Result<void> set_package_inclusion(IFileSystem &a_files, const Path &a_contentRoot,
                                                 const AssetPackagePlan &a_plan, std::string_view a_assetId,
                                                 bool a_include);
} // namespace cue
