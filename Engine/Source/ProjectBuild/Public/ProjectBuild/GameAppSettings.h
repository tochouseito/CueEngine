#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include <Foundation/DisplaySettings.h>
#include <Foundation/Result.h>
#include <RenderData/SceneDisplay.h>
#include <RenderData/SceneLightingMode.h>
#include <RenderData/SceneResourceSettings.h>

namespace cue
{
class IFileSystem;
class Project;

inline constexpr std::size_t k_maxGameAppWindowTitleBytes = 256;
inline constexpr std::size_t k_maxGameAppExecutableNameBytes = 128;
inline constexpr std::uint32_t k_defaultGameAppGpuTextureMiB = 256;
inline constexpr std::uint32_t k_maxGameAppGpuTextureMiB = 65536;

inline constexpr std::uint32_t k_defaultGameAppCpuCacheMiB = 64;
inline constexpr std::uint32_t k_maxGameAppCpuCacheMiB = 65536;
inline constexpr std::uint32_t k_defaultGameAppStreamingQueue = 256;
inline constexpr std::uint32_t k_maxGameAppStreamingQueue = 4096;

/// @brief 製品 App の表示名・配布名・GPU 予算・描画設定。空欄の名前は Project の既定値を使う
struct GameAppSettings final
{
    std::string windowTitle;
    // 拡張子を除く配布名。内部の applicationName や Game Target には使用しない
    std::string executableName;
    std::uint32_t gpuTextureBudgetMiB = k_defaultGameAppGpuTextureMiB;
    SceneLightingMode lightingMode = SceneLightingMode::Forward;
    bool useScreenEdgeLod = false;
    bool useBillboardLod = false;
    bool isVignetteEnabled = false;
    ScenePostProcess postProcess;
    DisplaySettings display;
    // CPU Cache は未使用分だけを保持し、0 なら保持しない。読込要求の上限は 1 件以上
    std::uint32_t cpuCacheMiB = k_defaultGameAppCpuCacheMiB;
    std::uint32_t streamingMaxQueued = k_defaultGameAppStreamingQueue;
    SceneResourceSettings sceneResources;

    bool operator==(const GameAppSettings &) const = default;
};

/// @brief 製品 App の各項目が GameStartup と Build の契約に合うか検証する
[[nodiscard]] Result<void> validate_game_app_settings(const GameAppSettings &a_settings);
/// @brief Project と共に管理する設定を読み込む。旧 Project で File がなければ既定値を返す
[[nodiscard]] Result<GameAppSettings> load_game_app_settings(IFileSystem &a_files, const Project &a_project);
/// @brief 検証済みの設定を一括で置き換え、書き込み失敗時は旧設定を保全する
[[nodiscard]] Result<void> save_game_app_settings(IFileSystem &a_files, const Project &a_project,
                                                  const GameAppSettings &a_settings);
} // namespace cue
