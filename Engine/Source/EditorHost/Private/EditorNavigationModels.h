#pragma once

#include <algorithm>
#include <memory>
#include <string_view>
#include <utility>

#include <Assets/AssetCatalog.h>
#include <Assets/ModelAsset.h>
#include <Assets/ResourceManager.h>
#include <SceneRuntime/NavigationBake.h>

#include "SceneViewDebug.h"

namespace cue
{
/// @brief Scene View で保持している Mesh を優先し、未登録の Model だけを生成時に読む
/// 編集状態と FileSystem を借用するため、同じ Editor の描画または Bake 処理中だけ使う
[[nodiscard]] inline navigationModelLookup make_navigation_model_lookup(const auto &a_editing, IFileSystem &a_files)
{
    using lookupResult = Result<std::shared_ptr<const ModelResource>>;
    return [&a_editing, &a_files](std::string_view a_id) -> lookupResult
    {
        if (!a_editing.assetCatalog)
        {
            return lookupResult::failure({ErrorCategory::InvalidState, "EditorNavigation.catalog"});
        }
        auto asset = a_editing.assetCatalog->model(a_id);
        if (!asset.has_value())
        {
            return lookupResult::failure(*asset.try_error());
        }
        const auto &model = **asset.try_value();
        const auto bound = std::ranges::find(a_editing.meshBounds, a_id, &SceneViewMeshBounds::assetId);
        if (!a_editing.needsRenderAssetRefresh && bound != a_editing.meshBounds.end() && bound->mesh)
        {
            return lookupResult::success(std::make_shared<const ModelResource>(ModelResource{model, bound->mesh}));
        }
        auto loaded = read_model_asset(a_files, model.source);
        if (!loaded.has_value())
        {
            return lookupResult::failure(*loaded.try_error());
        }
        if (loaded.try_value()->asset.assetId != a_id)
        {
            return lookupResult::failure({ErrorCategory::InvalidState, "EditorNavigation.model_changed"});
        }
        auto data = loaded.take_value();
        return lookupResult::success(std::make_shared<const ModelResource>(
            ModelResource{std::move(data.asset), std::make_shared<const MeshData>(std::move(data.mesh))}));
    };
}
} // namespace cue
