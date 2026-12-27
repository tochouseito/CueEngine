#include "DungeonStorage.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace game
{
namespace
{
/// @brief 現在のユーザーに属する設定ディレクトリを求め、作業ディレクトリの変更から保存先を独立させる
std::filesystem::path settings_directory()
{
#if defined(_WIN32)
    wchar_t *environment = nullptr;
    const auto copied = _wdupenv_s(&environment, nullptr, L"LOCALAPPDATA");
    const std::unique_ptr<wchar_t, decltype(&std::free)> value(environment, &std::free);
    const std::filesystem::path root = copied == 0 && value ? std::filesystem::path(value.get()) :
                                                            std::filesystem::path{};
#else
    const char *configHome = std::getenv("XDG_CONFIG_HOME");
    std::filesystem::path root = configHome ? std::filesystem::path(configHome) : std::filesystem::path{};
    if (!root.is_absolute())
    {
        const char *home = std::getenv("HOME");
        root = home ? std::filesystem::path(home) / ".config" : std::filesystem::path{};
    }
#endif
    if (!root.is_absolute())
    {
        return {};
    }
    const auto profile = root / "Dungeon";
    // 章をまたぐチェックポイントと設定を、通常プレイとは別の場所に保持する
    return is_exhibition_mode() ? profile / "Exhibition" : profile;
}

/// @brief 完全に書き終えた設定を同じユーザー Directory 内で置き換える
bool save_settings(std::string_view a_name, std::string_view a_text)
{
    const auto directory = settings_directory();
    if (directory.empty())
    {
        return false;
    }

    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error)
    {
        return false;
    }

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto staging = directory / ("settings-" + std::to_string(stamp));
    if (!std::filesystem::create_directory(staging, error))
    {
        return false;
    }

    const auto temporary = staging / a_name;
    std::ofstream output(temporary, std::ios::binary);
    output << a_text;
    output.close();
    if (output)
    {
        std::filesystem::rename(temporary, directory / a_name, error);
    }
    const bool saved = output && !error;
    if (!saved)
    {
        std::filesystem::remove(temporary, error);
    }
    std::filesystem::remove(staging, error);
    return saved;
}

constexpr int k_checkpointVersion = 2;
constexpr int k_maxClearedChapters = 10'000;

/// @brief 保存形式の固定長フィールドを読み、欠落、余剰、オーバーフローを拒否する
bool read_numbers(std::istream &a_input, std::span<int> a_fields)
{
    std::array<char, 96> text{};
    a_input.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (a_input.bad() || a_input.gcount() == static_cast<std::streamsize>(text.size()))
    {
        return false;
    }

    const char *cursor = text.data();
    const char *end = cursor + a_input.gcount();
    for (auto &field : a_fields)
    {
        const auto [next, error] = std::from_chars(cursor, end, field);
        const char separator = &field == &a_fields.back() ? '\n' : ' ';
        if (error != std::errc{} || next == end || *next != separator)
        {
            return false;
        }
        cursor = next + 1;
    }
    return cursor == end;
}

/// @brief Player の持ち物と成長値を読み込み、破損した数値や装備の矛盾を拒否する
bool has_valid_inventory(const CampaignProgress &a_progress) noexcept
{
    return a_progress.clearedDungeons >= 1 && a_progress.clearedDungeons <= k_maxClearedChapters &&
           a_progress.gold >= 0 && a_progress.gold <= k_maxGold &&
           a_progress.potions >= 0 && a_progress.potions <= k_maxPotions &&
           a_progress.experience >= 0 && a_progress.experience <= k_maxExperience &&
           (a_progress.hero == HeroClass::Vanguard || a_progress.hero == HeroClass::Scout) &&
           (!a_progress.swordEquipped || a_progress.ownsSword);
}

/// @brief 次章の参照は正規 UUID のみを記録し、空欄は完了済みのキャンペーンを表す
bool is_scene_id(std::string_view a_id) noexcept
{
    if (a_id.size() != 36 || a_id == "00000000-0000-0000-0000-000000000000")
    {
        return false;
    }
    for (std::size_t i = 0; i < a_id.size(); ++i)
    {
        const auto c = a_id[i];
        const bool isSeparator = i == 8 || i == 13 || i == 18 || i == 23;
        if (isSeparator ? c != '-' : !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
        {
            return false;
        }
    }
    return true;
}

/// @brief 1 行のチェックポイントを固定フィールドに分け、余剰フィールドを検出する
template <std::size_t N>
bool split_fields(std::string_view a_line, std::array<std::string_view, N> &a_fields) noexcept
{
    for (auto &field : a_fields)
    {
        const auto separator = a_line.find(&field == &a_fields.back() ? '\n' : ' ');
        if (separator == 0 || separator == std::string_view::npos)
        {
            return false;
        }
        field = a_line.substr(0, separator);
        a_line.remove_prefix(separator + 1);
    }
    return a_line.empty();
}

/// @brief 区切り文字を除いた数値が最後まで正しいか確認する
bool read_int(std::string_view a_value, int &a_destination) noexcept
{
    const auto end = a_value.data() + a_value.size();
    const auto parsed = std::from_chars(a_value.data(), end, a_destination);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

/// @brief 旧 2 章版の装備と所持品を保ち、続行先はタイトルの旧参照から解決する
CampaignCheckpoint read_legacy_checkpoint(std::string_view a_line)
{
    std::array<std::string_view, 6> fields{};
    if (!split_fields(a_line, fields))
    {
        return {CheckpointStatus::Invalid, {}};
    }
    CampaignProgress progress;
    if (!read_int(fields[1], progress.clearedDungeons) || !read_int(fields[2], progress.gold) ||
        !read_int(fields[3], progress.potions) || (fields[4] != "0" && fields[4] != "1") ||
        (fields[5] != "0" && fields[5] != "1"))
    {
        return {CheckpointStatus::Invalid, {}};
    }
    progress.ownsSword = fields[4] == "1";
    progress.swordEquipped = fields[5] == "1";
    if (!has_valid_inventory(progress) || progress.clearedDungeons > 2)
    {
        return {CheckpointStatus::Invalid, {}};
    }
    progress.lastChapter = progress.clearedDungeons == 1 ? "bronze" : "lower";
    return {CheckpointStatus::Ready, std::move(progress), true};
}
} // namespace

bool is_chapter_key(std::string_view a_key) noexcept
{
    return !a_key.empty() && a_key.size() <= 40 && std::ranges::all_of(a_key, [](char a_char)
    {
        return (a_char >= 'a' && a_char <= 'z') || (a_char >= '0' && a_char <= '9') || a_char == '_';
    });
}

bool is_exhibition_mode() noexcept
{
#if defined(_WIN32)
    char *environment = nullptr;
    const auto copied = _dupenv_s(&environment, nullptr, "DUNGEON_EXHIBITION");
    const std::unique_ptr<char, decltype(&std::free)> value(environment, &std::free);
    return copied == 0 && value && std::string_view(value.get()) == "1";
#else
    const char *value = std::getenv("DUNGEON_EXHIBITION");
    return value && std::string_view(value) == "1";
#endif
}

AudioPreferences read_audio_preferences()
{
    const auto directory = settings_directory();
    if (directory.empty())
    {
        return {};
    }
    std::ifstream settings(directory / "audio.txt", std::ios::binary);
    std::array<int, 3> volumes{};
    if (!read_numbers(settings, volumes))
    {
        return {};
    }
    for (const int volume : volumes)
    {
        if (volume < 0 || volume > 100)
        {
            return {};
        }
    }
    return {volumes[0], volumes[1], volumes[2]};
}

bool write_audio_preferences(const AudioPreferences &a_preferences)
{
    return save_settings("audio.txt", std::to_string(a_preferences.master) + ' ' +
        std::to_string(a_preferences.bgm) + ' ' + std::to_string(a_preferences.sfx) + '\n');
}

CampaignCheckpoint read_campaign_checkpoint()
{
    const auto directory = settings_directory();
    if (directory.empty())
    {
        return {CheckpointStatus::Invalid, {}};
    }

    const auto path = directory / "campaign.txt";
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        std::error_code error;
        const bool exists = std::filesystem::exists(path, error);
        return {exists || error ? CheckpointStatus::Invalid : CheckpointStatus::Missing, {}};
    }

    std::array<char, 256> text{};
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (input.bad() || input.gcount() == static_cast<std::streamsize>(text.size()))
    {
        return {CheckpointStatus::Invalid, {}};
    }
    const std::string_view line(text.data(), static_cast<std::size_t>(input.gcount()));
    if (line.starts_with("1 "))
    {
        return read_legacy_checkpoint(line);
    }

    std::array<std::string_view, 10> fields{};
    if (!split_fields(line, fields))
    {
        return {CheckpointStatus::Invalid, {}};
    }
    int version = 0;
    CampaignProgress progress;
    if (!read_int(fields[0], version) || version != k_checkpointVersion ||
        !read_int(fields[1], progress.clearedDungeons) || !read_int(fields[2], progress.gold) ||
        !read_int(fields[3], progress.potions) || !read_int(fields[6], progress.experience) ||
        (fields[4] != "0" && fields[4] != "1") || (fields[5] != "0" && fields[5] != "1") ||
        (fields[7] != "vanguard" && fields[7] != "scout") ||
        !is_chapter_key(fields[8]) || (fields[9] != "-" && !is_scene_id(fields[9])))
    {
        return {CheckpointStatus::Invalid, {}};
    }
    progress.ownsSword = fields[4] == "1";
    progress.swordEquipped = fields[5] == "1";
    progress.hero = fields[7] == "scout" ? HeroClass::Scout : HeroClass::Vanguard;
    if (!has_valid_inventory(progress))
    {
        return {CheckpointStatus::Invalid, {}};
    }
    progress.lastChapter = fields[8];
    if (fields[9] != "-")
    {
        progress.nextScene = fields[9];
    }
    return {CheckpointStatus::Ready, std::move(progress)};
}

bool write_campaign_checkpoint(const CampaignProgress &a_progress)
{
    if (!has_valid_inventory(a_progress) || !is_chapter_key(a_progress.lastChapter) ||
        (!a_progress.nextScene.empty() && !is_scene_id(a_progress.nextScene)))
    {
        return false;
    }
    return save_settings("campaign.txt", std::to_string(k_checkpointVersion) + ' ' +
        std::to_string(a_progress.clearedDungeons) + ' ' + std::to_string(a_progress.gold) + ' ' +
        std::to_string(a_progress.potions) + ' ' + std::to_string(a_progress.ownsSword) + ' ' +
        std::to_string(a_progress.swordEquipped) + ' ' + std::to_string(a_progress.experience) + ' ' +
        (a_progress.hero == HeroClass::Scout ? "scout" : "vanguard") + ' ' + a_progress.lastChapter + ' ' +
        (a_progress.nextScene.empty() ? "-" : a_progress.nextScene) + '\n');
}
} // namespace game
