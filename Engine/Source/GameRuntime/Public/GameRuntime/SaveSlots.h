#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <Foundation/Path.h>
#include <Foundation/Result.h>
#include <Platform/FileSystem.h>
#include <Script/InputActionMap.h>

namespace cue
{
/// @brief 製品の進行状況を開発時や検証専用起動から変更させない
enum class SaveDomain
{
    Product,
    Play,
    Validation,
};

/// @brief Project ごとのセーブ領域。スロット番号だけで識別し、内容と版はゲーム側に任せる
/// FileSystem は非所有。所有者は利用を直列化し、全操作終了後に FileSystem を解放する
class SaveSlots final
{
public:
    static constexpr std::size_t k_defaultMaxBytes = 64 * 1024 * 1024;

    /// @brief Host が解決した絶対データ保存先、または Platform のユーザー別保存先の下に領域を確保する
    /// 基準 Directory は信頼済みとする。失敗時は作成途中の空 Directory が残ることがある
    [[nodiscard]] static Result<SaveSlots> create(IFileSystem &a_files, std::string_view a_projectId,
                                                  const Path &a_dataRoot = {}, std::size_t a_maxBytes = k_defaultMaxBytes,
                                                  SaveDomain a_domain = SaveDomain::Product);

    /// @brief 正規の保存 File だけをスロット番号の昇順で返す
    [[nodiscard]] Result<std::vector<std::uint32_t>> list() const;

    /// @brief 現在のデータを所有値で取得する。未保存・読取失敗・上限超過は Error で返す
    [[nodiscard]] Result<std::vector<std::byte>> load(std::uint32_t a_slot) const;

    /// @brief 未保存だけを nullopt で返す。空 File や読み込みエラーを未保存とみなさない
    [[nodiscard]] Result<std::optional<std::vector<std::byte>>> load_if_saved(std::uint32_t a_slot) const;

    /// @brief 入力は呼出期間だけ借用し、同じ Directory で置換する。公開失敗時は旧データを保持する
    [[nodiscard]] Result<FileSaveOutcome> save(std::uint32_t a_slot, std::span<const std::byte> a_data);

    /// @brief 指定したスロットだけを削除する。未保存時は false を返す
    [[nodiscard]] Result<bool> remove(std::uint32_t a_slot);

    /// @brief 進行セーブから隔離された個人の入力設定を扱う。失敗時は利用中の割当を維持する
    [[nodiscard]] Result<void> input_profile(InputProfileOperation a_operation, std::uint32_t a_player,
                                             const InputActionMap &a_defaults, InputActionMap &a_current);

private:
    /// @brief 検証済みの保存先を所有する
    SaveSlots(IFileSystem &a_files, Path a_root, std::size_t a_maxBytes);

    /// @brief Link や Directory をセーブデータとして読み書きしない
    [[nodiscard]] Result<Path> resolve(std::uint32_t a_slot, bool *a_exists = nullptr) const;

    IFileSystem &m_files;
    Path m_root;
    std::size_t m_maxBytes;
};
} // namespace cue
