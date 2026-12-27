#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string_view>

#include "DungeonStorage.h"

namespace
{
/// @brief 検証専用の作業領域と子 Process の保存先が一致する場合だけ書込みを許可する
bool has_test_profile(const std::filesystem::path &a_profile)
{
    wchar_t *directory = nullptr;
    const auto result = _wdupenv_s(&directory, nullptr, L"LOCALAPPDATA");
    const std::unique_ptr<wchar_t, decltype(&std::free)> owner(directory, &std::free);
    return result == 0 && owner && a_profile.is_absolute() && a_profile == std::filesystem::path(owner.get()) &&
           a_profile.parent_path().filename().wstring().starts_with(L"CueDungeonCheck-") &&
           std::filesystem::is_regular_file(a_profile / "test-profile") && !game::is_exhibition_mode();
}

/// @brief 別のバイナリが保存した進行と音量を全フィールドで照合する
bool matches(const game::CampaignCheckpoint &a_checkpoint, std::string_view a_next, int a_gold)
{
    const auto &progress = a_checkpoint.progress;
    const auto audio = game::read_audio_preferences();
    return a_checkpoint.status == game::CheckpointStatus::Ready && !a_checkpoint.isLegacy &&
           progress.clearedDungeons == 1 && progress.gold == a_gold && progress.potions == 2 && progress.ownsSword &&
           progress.swordEquipped && progress.experience == 9 && progress.hero == game::HeroClass::Scout &&
           progress.lastChapter == "bronze" && progress.nextScene == a_next && audio.master == 75 && audio.bgm == 42 &&
           audio.sfx == 60;
}
} // namespace

/// @brief 実プロジェクトの保存処理を旧版・移行版の順に独立した Process から呼ぶ
int wmain(int a_count, wchar_t **a_arguments)
{
    if (a_count != 4 || !has_test_profile(a_arguments[1]))
    {
        std::fprintf(stderr, "Expected isolated LOCALAPPDATA and test profile\n");
        return 1;
    }
    const std::wstring_view action(a_arguments[2]);
    const auto next = std::filesystem::path(a_arguments[3]).string();
    auto checkpoint = game::read_campaign_checkpoint();
    if (action == L"seed")
    {
        game::CampaignProgress progress{1, 57, 2, true, true, 9, game::HeroClass::Scout, "bronze", next};
        return checkpoint.status == game::CheckpointStatus::Missing && game::write_audio_preferences({75, 42, 60}) &&
                       game::write_campaign_checkpoint(progress) && matches(game::read_campaign_checkpoint(), next, 57)
                   ? 0
                   : 1;
    }
    if (action == L"update")
    {
        if (!matches(checkpoint, next, 57))
        {
            return 1;
        }
        checkpoint.progress.gold += 10;
        return game::write_campaign_checkpoint(checkpoint.progress) ? 0 : 1;
    }
    if (action == L"verify")
    {
        return matches(checkpoint, next, 67) ? 0 : 1;
    }
    if (action == L"legacy")
    {
        const auto &progress = checkpoint.progress;
        return checkpoint.status == game::CheckpointStatus::Ready && checkpoint.isLegacy &&
                       progress.clearedDungeons == 2 && progress.lastChapter == "lower" && progress.gold == 25 &&
                       progress.potions == 1 && progress.ownsSword && !progress.swordEquipped
                   ? 0
                   : 1;
    }
    if (action == L"invalid")
    {
        return checkpoint.status == game::CheckpointStatus::Invalid ? 0 : 1;
    }
    return 1;
}
