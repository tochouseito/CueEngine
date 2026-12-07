#include "RuntimeSceneTextures.h"

#include <algorithm>
#include <new>
#include <ranges>
#include <utility>
#include <vector>

namespace cue
{
namespace
{
/// @brief 保存済み UUID と衝突しない、Renderer 内だけの Material ID を作る
[[nodiscard]] std::string override_id(const RenderObjectData &a_object)
{
    std::string id = "cue://runtime/material/";
    if (a_object.materialId)
        id += *a_object.materialId;
    id += '/';
    id += a_object.textureOverride->assetId;
    return id;
}
} // namespace

Result<void> RuntimeSceneTextures::replace_scene_assets(ISceneRenderer &a_renderer,
                                                       std::span<const SceneMeshDesc> a_meshes,
                                                       std::span<const SceneMaterialDesc> a_materials)
{
    if (m_pending)
    {
        auto ready = a_renderer.poll_material_update();
        if (!ready.has_value())
        {
            return Result<void>::failure(*ready.try_error());
        }
        if (!*ready.try_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "SceneStreaming.render_busy"});
        }
        m_active = std::move(*m_pending);
        m_pending.reset();
    }
    auto replaced = a_renderer.set_assets(a_meshes, a_materials);
    if (replaced.has_value())
    {
        m_active.clear();
        m_rejectedIds.clear();
    }
    return replaced;
}

Result<void> RuntimeSceneTextures::begin_update(ISceneRenderer &a_renderer, std::span<const SceneMaterialDesc> a_base,
                                               const materials &a_desired)
{
    std::vector<SceneMaterialDesc> definitions(a_base.begin(), a_base.end());
    definitions.reserve(a_base.size() + a_desired.size());
    for (const auto &[id, binding] : a_desired)
    {
        SceneMaterialDesc definition{id, {1, 1, 1, 1}, binding.texture};
        if (!binding.baseId.empty())
        {
            const auto base = std::ranges::find(a_base, binding.baseId, &SceneMaterialDesc::assetId);
            if (base == a_base.end())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument,
                                              "GameApp.texture_material_id:" + binding.baseId});
            }
            definition.baseColor = base->baseColor;
        }
        definitions.push_back(std::move(definition));
    }
    return a_renderer.begin_material_update(definitions);
}

Result<bool> RuntimeSceneTextures::prepare_frame(ISceneRenderer &a_renderer, std::span<const SceneMaterialDesc> a_base,
                                                  SceneRenderSnapshot &a_snapshot)
{
    using frameResult = Result<bool>;
    try
    {
        if (m_pending)
        {
            auto ready = a_renderer.poll_material_update();
            if (!ready.has_value())
                return frameResult::failure(*ready.try_error());
            if (*ready.try_value())
            {
                m_active = std::move(*m_pending);
                m_pending.reset();
            }
        }

        materials desired;
        for (const auto &object : a_snapshot.objects)
        {
            if (object.textureOverride)
                desired.try_emplace(override_id(object), Material{object.materialId.value_or(""), object.textureOverride});
        }

        if (desired == m_active)
        {
            m_rejectedIds.clear();
        }
        else if (!m_pending && (m_rejectedIds.empty() ||
                               !std::ranges::equal(desired | std::views::keys, m_rejectedIds)))
        {
            // Fence が完了するまで前の世代を使い、予算超過だけは元の Material にフォールバックする
            auto started = begin_update(a_renderer, a_base, desired);
            if (started.has_value())
            {
                m_rejectedIds.clear();
                m_pending.emplace(std::move(desired));
            }
            else if (started.try_error()->operation == k_textureBudgetError)
            {
                ++m_budgetRejections;
                const auto ids = desired | std::views::keys;
                m_rejectedIds.assign(ids.begin(), ids.end());
                auto retained = m_active;
                std::erase_if(retained, [&](const auto &a_entry)
                {
                    const auto found = desired.find(a_entry.first);
                    return found == desired.end() || found->second != a_entry.second;
                });
                // 不要になった Texture は超過時も新世代から外し、旧 Frame の返却に任せる
                if (retained != m_active)
                {
                    auto retired = begin_update(a_renderer, a_base, retained);
                    if (!retired.has_value())
                    {
                        return frameResult::failure(*retired.try_error());
                    }
                    m_pending.emplace(std::move(retained));
                }
            }
            else
            {
                return frameResult::failure(*started.try_error());
            }
        }

        bool hasApplied = false;
        for (auto &object : a_snapshot.objects)
        {
            if (!object.textureOverride)
                continue;
            const auto id = override_id(object);
            const auto existing = m_active.find(id);
            if (existing != m_active.end() && existing->second.texture == object.textureOverride)
            {
                object.materialId = id;
                hasApplied = true;
            }
            // Renderer が Frame へ渡す GPU 世代と、次の更新に必要な CPU 参照は別々に保持する
            object.textureOverride.reset();
        }
        return frameResult::success(hasApplied);
    }
    catch (const std::bad_alloc &)
    {
        return frameResult::failure({ErrorCategory::PlatformFailure, "GameApp.texture_materials.allocation"});
    }
}
} // namespace cue
