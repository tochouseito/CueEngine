#pragma once

#include <string>
#include <string_view>

namespace game
{
/// @brief UI と保存には 0〜100 の整数を使う。Mixer へ渡す時に正規化する
struct AudioPreferences final
{
    int master = 100;
    int bgm = 70;
    int sfx = 100;
};

constexpr int k_maxPotions = 9;
constexpr int k_maxGold = 1'000'000;
constexpr int k_maxExperience = 1'000'000;

enum class HeroClass
{
    Vanguard,
    Scout,
};

/// @brief クリア後に引き継ぐ所持品。途中の HP、位置、敵の状態は含めない
struct CampaignProgress final
{
    int clearedDungeons = 0;
    int gold = 10;
    int potions = 0;
    bool ownsSword = false;
    bool swordEquipped = false;
    int experience = 0;
    HeroClass hero = HeroClass::Vanguard;
    std::string lastChapter;
    std::string nextScene;
};

enum class CheckpointStatus
{
    Missing,
    Invalid,
    Ready,
};

struct CampaignCheckpoint final
{
    CheckpointStatus status = CheckpointStatus::Missing;
    CampaignProgress progress;
    bool isLegacy = false;
};

/// @brief Inspector と保存形式で使える安定した章 ID か確認する
[[nodiscard]] bool is_chapter_key(std::string_view a_key) noexcept;

/// @brief 展示ランチャーが指定した Process でだけ展示モードを使う
[[nodiscard]] bool is_exhibition_mode() noexcept;
/// @brief 設定が未登録または不正な場合は既定音量を返す
[[nodiscard]] AudioPreferences read_audio_preferences();
/// @brief 音量をユーザー設定へ保存する
[[nodiscard]] bool write_audio_preferences(const AudioPreferences &a_preferences);
/// @brief クリア済みのチェックポイントを読み、未作成と不正なデータを区別する
[[nodiscard]] CampaignCheckpoint read_campaign_checkpoint();
/// @brief 完全なチェックポイントを書き終えてから既存の進行を置き換える
[[nodiscard]] bool write_campaign_checkpoint(const CampaignProgress &a_progress);
} // namespace game
