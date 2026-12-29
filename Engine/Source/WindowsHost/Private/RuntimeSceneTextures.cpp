#include <WindowsHost/RuntimeSceneTextures.h>

#include <algorithm>
#include <new>
#include <ranges>
#include <utility>
#include <vector>

#include <Assets/ResourceManager.h>
#include <Foundation/Diagnostics.h>

namespace cue
{
namespace
{
/// @brief 保存済み UUID と衝突しない、Renderer 内だけの Material ID を作る
[[nodiscard]] std::string override_id(const RenderObjectData &a_object)
{
    std::string id = "cue://runtime/material/";
    if (a_object.materialId)
    {
        id += *a_object.materialId;
    }
    id += '/';
    id += a_object.textureOverride->assetId;
    return id;
}
} // namespace

Result<void> RuntimeSceneTextures::replace_scene_assets(ISceneRenderer &a_renderer,
                                                       std::span<const SceneMeshDesc> a_meshes,
                                                       std::span<const SceneMaterialDesc> a_materials,
                                                       bool a_isUnloading)
{
    // Unload の Copy を、取り消した Scene の Copy の後ろへ提出して待たない
    // Script からの Material 設定は呼出中に World と描画側を揃える
    if (a_isUnloading && m_isSceneDiscarding)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "SceneStreaming.render_busy"});
    }
    auto ready = poll_override(a_renderer);
    if (!ready.has_value())
    {
        return Result<void>::failure(*ready.try_error());
    }
    if (!*ready.try_value())
    {
        m_willRetryScene = true;
        return Result<void>::failure({ErrorCategory::InvalidState, "SceneStreaming.render_busy"});
    }
    auto replaced = a_renderer.set_assets(a_meshes, a_materials);
    if (replaced.has_value())
    {
        m_active.clear();
        m_rejectedIds.clear();
        m_missingUiImages.clear();
    }
    else if (replaced.try_error()->operation == k_textureBudgetError)
    {
        ++m_budgetRejections;
    }
    return replaced;
}

Result<void> RuntimeSceneTextures::begin_scene_assets(ISceneRenderer &a_renderer,
                                                     std::span<const SceneMeshDesc> a_meshes,
                                                     std::span<const SceneMaterialDesc> a_materials, JobSystem *a_jobs)
{
    auto ready = poll_override(a_renderer);
    if (!ready.has_value())
    {
        return Result<void>::failure(*ready.try_error());
    }
    if (!*ready.try_value() || m_isSceneDiscarding)
    {
        // 既存の上書きが今 Frame で完了しても、次回の Scene 準備より先に新しい上書きを始めない
        m_willRetryScene = true;
        return Result<void>::failure({ErrorCategory::InvalidState, "SceneStreaming.render_busy"});
    }
    auto started = a_renderer.begin_asset_update(a_meshes, a_materials, a_jobs);
    if (started.has_value())
    {
        m_isScenePreparing = true;
    }
    else if (started.try_error()->operation == k_textureBudgetError)
    {
        ++m_budgetRejections;
    }
    else if (started.try_error()->operation == "JobSystem.submit.full" ||
             started.try_error()->operation == "SceneStreaming.render_busy")
    {
        m_willRetryScene = true;
        return Result<void>::failure({ErrorCategory::InvalidState, "SceneStreaming.render_busy"});
    }
    return started;
}

Result<bool> RuntimeSceneTextures::poll_scene_assets(ISceneRenderer &a_renderer)
{
    auto ready = a_renderer.poll_asset_update();
    if (!ready.has_value() && ready.try_error()->operation == k_textureBudgetError)
    {
        ++m_budgetRejections;
    }
    return ready;
}

Result<void> RuntimeSceneTextures::commit_scene_assets(ISceneRenderer &a_renderer)
{
    auto committed = a_renderer.commit_asset_update();
    if (committed.has_value())
    {
        m_active.clear();
        m_rejectedIds.clear();
        m_missingUiImages.clear();
        m_isScenePreparing = false;
    }
    return committed;
}

void RuntimeSceneTextures::cancel_scene_assets(ISceneRenderer &a_renderer) noexcept
{
    a_renderer.cancel_asset_update();
    m_isScenePreparing = false;
    m_isSceneDiscarding = true;
}

Result<bool> RuntimeSceneTextures::poll_override(ISceneRenderer &a_renderer)
{
    if (!m_pending)
    {
        return Result<bool>::success(true);
    }
    auto ready = a_renderer.poll_material_update();
    if (ready.has_value() && *ready.try_value())
    {
        m_active = std::move(*m_pending);
        m_pending.reset();
    }
    return ready;
}

Result<void> RuntimeSceneTextures::begin_update(ISceneRenderer &a_renderer, std::span<const SceneMaterialDesc> a_base,
                                               const materials &a_desired, JobSystem *a_jobs)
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
            // Script の Texture 上書きでも、元 Material の質感と描画方式を引き継ぐ
            definition = *base;
            definition.assetId = id;
            definition.texture = binding.texture;
        }
        definitions.push_back(std::move(definition));
    }
    return a_renderer.begin_material_update(definitions, a_jobs);
}

Result<bool> RuntimeSceneTextures::prepare_frame(ISceneRenderer &a_renderer, std::span<const SceneMaterialDesc> a_base,
                                                 SceneRenderSnapshot &a_snapshot, JobSystem *a_jobs,
                                                 ResourceManager *a_resources, const sceneSpriteResolver &a_resolveSprite)
{
    using frameResult = Result<bool>;
    try
    {
        const bool willRetryScene = std::exchange(m_willRetryScene, false);
        if (m_isSceneDiscarding)
        {
            auto ready = a_renderer.poll_asset_update();
            if (!ready.has_value())
            {
                return frameResult::failure(*ready.try_error());
            }
            m_isSceneDiscarding = !*ready.try_value();
        }
        auto overrideReady = poll_override(a_renderer);
        if (!overrideReady.has_value())
        {
            return frameResult::failure(*overrideReady.try_error());
        }

        materials desired;
        for (const auto &object : a_snapshot.objects)
        {
            if (object.textureOverride)
            {
                desired.try_emplace(override_id(object), Material{object.materialId.value_or(""), object.textureOverride});
            }
        }
        // 動的 Scene の Effect と UI も同じ更新世代を使い、起動時の Texture と重複して登録しない
        const auto addSprite = [&](const std::string &a_textureId) -> Result<void>
        {
            if (a_textureId.empty() || !a_resources || desired.contains(a_textureId) ||
                std::ranges::find(a_base, a_textureId, &SceneMaterialDesc::assetId) != a_base.end())
            {
                return Result<void>::success();
            }
            if (a_resolveSprite)
            {
                if (auto texture = a_resolveSprite(a_textureId))
                {
                    if (texture->data.isCube || texture->assetId != a_textureId)
                    {
                        return Result<void>::failure(
                            {ErrorCategory::InvalidArgument, "GameApp.sprite_texture_mismatch"});
                    }
                    desired.try_emplace(a_textureId, Material{{}, std::move(texture)});
                    return Result<void>::success();
                }
            }
            // 頻繁に位置を変える画像でも、同じ世代の読込や転送要求を Frame ごとに発行しない
            const auto &known = m_pending ? *m_pending : m_active;
            if (const auto existing = known.find(a_textureId); existing != known.end())
            {
                desired.emplace(*existing);
                return Result<void>::success();
            }
            const auto id = AssetId::parse(a_textureId, AssetKind::Texture);
            if (!id.has_value())
            {
                return Result<void>::failure(*id.try_error());
            }
            auto texture = a_resources->load_texture(*id.try_value());
            if (!texture.has_value())
            {
                return Result<void>::failure(*texture.try_error());
            }
            if ((*texture.try_value())->data.isCube)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "GameApp.sprite_texture_not_2d"});
            }
            desired.try_emplace(a_textureId, Material{{}, texture.take_value()});
            return Result<void>::success();
        };
        for (const auto &emitter : a_snapshot.effectEmitters)
        {
            if (emitter.textureAssetId)
            {
                auto added = addSprite(*emitter.textureAssetId);
                if (!added.has_value())
                {
                    return frameResult::failure(*added.try_error());
                }
            }
        }
        // Scene 画像と Script の追従画像は同じ要求・転送・解放の対象にする
        for (const auto &item : a_snapshot.gameUi)
        {
            if (auto added = addSprite(item.textureAssetId); !added.has_value())
            {
                return frameResult::failure(*added.try_error());
            }
        }
        // Script 側で差し替えた装飾の不備は、その画像だけを飛ばしてゲームを継続する
        std::set<std::string, std::less<>> missing;
        for (auto &shape : a_snapshot.gameUiShapes)
        {
            auto &id = shape.textureAssetId;
            if (id.empty())
            {
                continue;
            }
            if (m_missingUiImages.contains(id) || missing.contains(id))
            {
                missing.insert(id);
                id.clear();
                continue;
            }
            if (auto added = addSprite(id); !added.has_value())
            {
                report_log_error("GameUI", *added.try_error(), LogLevel::Warning);
                missing.insert(id);
                id.clear();
            }
        }
        m_missingUiImages = std::move(missing);

        if (desired == m_active)
        {
            m_rejectedIds.clear();
        }
        else if (!m_pending && !m_isScenePreparing && !m_isSceneDiscarding && !willRetryScene &&
                 (m_rejectedIds.empty() ||
                               !std::ranges::equal(desired | std::views::keys, m_rejectedIds)))
        {
            // Fence が完了するまで前の世代を使い、予算超過だけは元の Material にフォールバックする
            auto started = begin_update(a_renderer, a_base, desired, a_jobs);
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
                    auto retired = begin_update(a_renderer, a_base, retained, a_jobs);
                    if (!retired.has_value())
                    {
                        return frameResult::failure(*retired.try_error());
                    }
                    m_pending.emplace(std::move(retained));
                }
            }
            else if (started.try_error()->operation != "SceneStreaming.render_busy")
            {
                return frameResult::failure(*started.try_error());
            }
        }

        bool hasApplied = false;
        for (auto &object : a_snapshot.objects)
        {
            if (!object.textureOverride)
            {
                continue;
            }
            const auto id = override_id(object);
            const auto existing = m_active.find(id);
            if (existing != m_active.end() && existing->second.texture == object.textureOverride)
            {
                // 動的 Texture 用の材質も同じ Graph を持つ。明示 Slot が優先される場合はその参照を保つ
                if (object.materialId && std::ranges::none_of(object.materialSlotOverrides, [](const auto &a_slot)
                                                              { return a_slot.slotId == "default"; }))
                {
                    for (auto &parameter : object.materialParameters)
                    {
                        if (parameter.slotId == "default" && parameter.materialId == *object.materialId)
                        {
                            parameter.materialId = id;
                        }
                    }
                }
                object.materialId = id;
                hasApplied = true;
            }
            // Renderer が Frame へ渡す GPU 世代と、次の更新に必要な CPU 参照は別々に保持する
            object.textureOverride.reset();
        }
        for (auto &emitter : a_snapshot.effectEmitters)
        {
            if (emitter.textureAssetId && !m_active.contains(*emitter.textureAssetId) &&
                std::ranges::find(a_base, *emitter.textureAssetId, &SceneMaterialDesc::assetId) == a_base.end())
            {
                // 転送中の短い Burst も表示できるよう、既定 Sprite で描画する
                emitter.textureAssetId.reset();
            }
        }
        const auto hidePendingImages = [&](auto &a_items)
        {
            for (auto &item : a_items)
            {
                if (!item.textureAssetId.empty() && !m_active.contains(item.textureAssetId) &&
                    std::ranges::find(a_base, item.textureAssetId, &SceneMaterialDesc::assetId) == a_base.end())
                {
                    // 古い世代の Descriptor を参照せず、転送完了までは画像だけを保留する
                    item.textureAssetId.clear();
                }
            }
        };
        hidePendingImages(a_snapshot.gameUi);
        hidePendingImages(a_snapshot.gameUiShapes);
        return frameResult::success(hasApplied);
    }
    catch (const std::bad_alloc &)
    {
        return frameResult::failure({ErrorCategory::PlatformFailure, "GameApp.texture_materials.allocation"});
    }
}
} // namespace cue
