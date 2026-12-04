#pragma once

#include <memory>
#include <span>
#include <stop_token>
#include <string>

#include <Assets/TextureData.h>
#include <Foundation/Result.h>
#include <WindowsHost/SceneAssets.h>

namespace cue
{
class ResourceManager;
struct MaterialAsset;
struct ModelAsset;

namespace detail
{
/// @brief Texture のデコード結果を Asset ID に結び付け、画素を複製せずに共有する
[[nodiscard]] Result<std::shared_ptr<const TextureResource>>
make_texture_resource(Result<TextureData> a_decoded, const std::string &a_id);

/// @brief 同じ ID 空間で解決した CPU 資源を描画へ渡し、どれかの失敗時は部分値を公開しない
/// Manager と列挙値は呼出中だけ借用する。成功した描画登録値は資源を所有する
[[nodiscard]] Result<SceneAssets> load_scene_assets(ResourceManager &a_manager, std::span<const ModelAsset> a_models,
                                                   std::span<const MaterialAsset> a_materials,
                                                   std::stop_token a_stop);
} // namespace detail
} // namespace cue
