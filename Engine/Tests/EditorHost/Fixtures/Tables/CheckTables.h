#pragma once

#include <Script/ModuleEntry.h>

namespace validation
{
/// @brief CSV の関連付けとローカライズを CueRuntime の開始時に検査する
class CheckTables : public cue::Behaviour
{
  public:
    void update() override = 0;

    /// @brief 読み込んだ値に応じて検証対象の位置を変える
    void check(const cue::TableRef<cue::ItemRow> &a_items, const cue::TableRef<cue::ItemNameRow> &a_names,
               const cue::TableRef<cue::EnemyRow> &a_enemies)
    {
        const auto sword = open_table(a_items).get("iron_sword");
        const auto names = open_table(a_names);
        const auto name = names.get(sword.nameKey);
        const auto enemy = open_table(a_enemies).get("slime");
        const auto enemyName = names.get(enemy.nameKey);
        if (name.ja != "鉄の剣" || name.en != "Iron Sword" || sword.price != 300 ||
            enemy.hp != sword.attack + 20 || enemy.attack != 3 || enemy.attackIntervalMs != 750 ||
            enemyName.ja != "スライム" || enemyName.en != "Slime")
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "RotateCube.test_table_values"};
        }
        // 同じ Cook 済みテーブルの言語を変更し、欠損時も表示文字列が得られることを確認する
        cue::GameLocalization labels(names);
        const auto japanese = labels.text(sword.nameKey);
        labels.set_language(cue::GameLanguage::English);
        const auto english = labels.text(sword.nameKey);
        const auto enemyEnglish = labels.text(enemy.nameKey);
        labels.set_language(cue::GameLanguage::Japanese);
        if (japanese != "鉄の剣" || english != "Iron Sword" || enemyEnglish != "Slime" ||
            labels.text(enemy.nameKey) != "スライム" || labels.text("no.translation") != "no.translation" ||
            labels.text("no.translation", "名前未設定") != "名前未設定")
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "RotateCube.localization"};
        }
        transform.position.x = static_cast<float>(sword.attack) / 100.0f;
        auto camera = find_by_name("Camera");
        if (!camera.has_value())
        {
            throw *camera.try_error();
        }
        auto selected = camera.try_value()->set_main_camera();
        if (!selected.has_value())
        {
            throw *selected.try_error();
        }
    }
};
} // namespace validation
