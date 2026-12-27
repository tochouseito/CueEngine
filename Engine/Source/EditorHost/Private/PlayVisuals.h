#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <utility>

#include <RenderData/RenderScene.h>
#include <Scene/Scene.h>

namespace cue
{
/// @brief Play 用の可変 Scene にだけ最後に登録できた描画参照を記録する。
/// Asset 更新が失敗・延期した場合も同じ Entity の直前の参照を用い、位置は現在値を維持する
template <typename Registered>
void resolve_play_visuals(SceneDescriptor &a_play, const std::unordered_map<std::string, std::size_t> &a_indices,
                          SceneRenderSnapshot &a_frame, Registered a_registered)
{
    if (a_frame.objectIds.size() != a_frame.objects.size())
    {
        return;
    }
    for (std::size_t i = 0; i < a_frame.objects.size(); ++i)
    {
        const auto &id = a_frame.objectIds[i];
        const auto index = a_indices.find(id);
        if (id.empty() || index == a_indices.end() || index->second >= a_play.objects.size())
        {
            continue;
        }
        auto &object = a_play.objects[index->second];
        if (object.objectId != id || !object.mesh)
        {
            continue;
        }
        auto &current = a_frame.objects[i];
        auto &mesh = *object.mesh;
        auto &slots = object.materialSlotOverrides;
        if (a_registered(current))
        {
            // 通常フレームでは参照が変わったときだけ文字列と配列を複製する
            if (mesh.assetId != current.meshId || mesh.modelMeshIndex != current.modelMeshIndex)
            {
                mesh.assetId = current.meshId;
                mesh.modelMeshIndex = current.modelMeshIndex;
                mesh.animation.reset();
                mesh.locomotion.reset();
                mesh.controller.reset();
                mesh.animationMarkers.clear();
            }
            if (!current.materialId)
            {
                object.material.reset();
            }
            else if (!object.material || object.material->assetId != *current.materialId)
            {
                object.material = SceneMaterialDescriptor{*current.materialId};
            }
            if (!std::ranges::equal(slots, current.materialSlotOverrides, [](const auto &a_left, const auto &a_right)
                { return a_left.slotId == a_right.slotId && a_left.materialAssetId == a_right.materialAssetId; }))
            {
                slots.clear();
                for (const auto &entry : current.materialSlotOverrides)
                {
                    slots.push_back({entry.slotId, entry.materialAssetId});
                }
            }
            continue;
        }

        // 未登録の形状・Slot を混ぜない。旧資源も破棄された場合は通常の欠落処理へ任せる
        RenderObjectData previous{current.world, mesh.assetId};
        previous.modelMeshIndex = mesh.modelMeshIndex;
        if (object.material)
        {
            previous.materialId = object.material->assetId;
        }
        for (const auto &entry : slots)
        {
            previous.materialSlotOverrides.push_back({entry.slotId, entry.materialAssetId});
        }
        if (a_registered(previous))
        {
            if (previous.meshId == current.meshId && previous.modelMeshIndex == current.modelMeshIndex)
            {
                previous.animation = current.animation;
            }
            previous.baseColorOverride = current.baseColorOverride;
            previous.textureOverride = current.textureOverride;
            current = std::move(previous);
        }
    }
}
} // namespace cue
