#include <Foundation/TextParser.h>

#include <span>
#include <string_view>

#include <GameRuntime/GameStartup.h>
#include <Project/Project.h>
#include <Scene/Scene.h>

#include "../Support/TemporaryFiles.h"

/// @brief 共通の行解析と Project、Scene、GameStartup の物理行番号を検証する
int main()
{
    cue::text::Lines lines("\xef\xbb\xbf\t key = a=b \r\n \t\r\nanswer = 42");
    const auto first = lines.next();
    const auto empty = lines.next();
    const auto last = lines.next();
    if (!first || !empty || !last || lines.next() || !empty->text.empty() || last->number != 3)
    {
        return 1;
    }
    const auto pair = first->key_value();
    const auto answer = last->key_value();
    int number = 0;
    if (!pair || pair->key != "key" || pair->value != "a=b" || !answer ||
        !cue::text::parse_number(answer->value, number) || number != 42)
    {
        return 2;
    }
    if (cue::text::parse_number("1x", number) || cue::text::parse_number("1 ", number) ||
        cue::text::parse_number("", number) || number != 42)
    {
        return 3;
    }

    // 空行とコメントを飛ばしても元ファイル上の行番号と従来の診断名を保つ
    constexpr std::string_view k_invalid = "\xef\xbb\xbf # example\r\n\t\r\ninvalid line\n";
    cue::tests::TemporaryFiles fixture;
    const auto file = fixture.root.join("test.cueproj");
    const auto bytes = std::as_bytes(std::span(k_invalid.data(), k_invalid.size()));
    if (!fixture.isCreated || !file.has_value() || !fixture.files->write_all(*file.try_value(), bytes, true).has_value())
    {
        return 4;
    }
    const auto project = cue::Project::load(*fixture.files, *file.try_value());
    const auto scene = cue::Scene::parse(k_invalid);
    const auto startup = cue::parse_game_startup(k_invalid);
    if (project.has_value() || project.try_error()->operation != "Project.syntax" || project.try_error()->nativeCode != 3 ||
        scene.has_value() || scene.try_error()->operation != "Scene.syntax" || scene.try_error()->nativeCode != 3 ||
        startup.has_value() || startup.try_error()->operation != "GameStartup.syntax" || startup.try_error()->nativeCode != 3)
    {
        return 5;
    }
    return 0;
}
