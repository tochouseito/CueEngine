#include "SceneStreaming.h"

#include <algorithm>
#include <new>
#include <utility>

#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/World.h>

namespace cue
{
namespace
{
/// @brief 転送の排他による延期だけを再試行する。機器喪失などのエラーは失敗にする
[[nodiscard]] bool retry_later(const Error &a_error)
{
    return a_error.category == ErrorCategory::InvalidState &&
           (a_error.operation == "SceneStreaming.render_busy" || a_error.operation == "ResourceManager.queue_full");
}
} // namespace

Result<std::uint32_t> SceneStreaming::change_visual(EntityHandle a_target, SceneInstanceHandle a_owner,
                                                    std::int32_t a_slot, std::uint32_t a_operation,
                                                    std::string_view a_id)
{
    using R = Result<std::uint32_t>;
    if (a_slot < -1 || a_slot >= static_cast<int>(k_maxModelMaterialSlots) || a_operation > CUE_VISUAL_CLEAR ||
        (a_slot < 0 && a_operation == CUE_VISUAL_CLEAR))
    {
        return R::failure({ErrorCategory::InvalidArgument, "VisualChange.arguments"});
    }
    auto found = std::ranges::find_if(m_visualChanges, [&](const auto &a_change)
                                      { return a_change.target == a_target && a_change.slot == a_slot; });
    if (a_operation == CUE_VISUAL_STATUS)
    {
        return R::success(found == m_visualChanges.end() ? std::uint32_t{CUE_VISUAL_IDLE} : found->state);
    }
    if (found == m_visualChanges.end())
    {
        if (a_operation == CUE_VISUAL_CANCEL || a_operation == CUE_VISUAL_CLEAR)
        {
            return R::success(CUE_VISUAL_IDLE);
        }
        try
        {
            found = m_visualChanges.emplace(m_visualChanges.end());
        }
        catch (const std::bad_alloc &)
        {
            return R::failure({ErrorCategory::PlatformFailure, "SceneStreaming.visual_budget"});
        }
        found->target = a_target;
        found->owner = a_owner;
        found->slot = a_slot;
    }
    // 再要求と取消は未公開の候補のみ破棄する。実際に描画中の世代は保持する
    auto &change = *found;
    if (change.state >= CUE_VISUAL_LOADING && change.state <= CUE_VISUAL_GPU_PENDING)
    {
        finish(change.candidate, CUE_SCRIPT_ASSET_CANCELLED);
        change.state = CUE_VISUAL_CANCELLED;
    }
    if (a_operation == CUE_VISUAL_CANCEL)
    {
        return R::success(change.state);
    }
    change.candidate = {};
    change.candidate.owner = a_owner;
    change.clearing = a_operation == CUE_VISUAL_CLEAR;
    if (change.clearing)
    {
        change.state = CUE_VISUAL_CPU_READY;
        return R::success(change.state);
    }
    const auto id = AssetId::parse(a_id, a_slot < 0 ? AssetKind::Model : AssetKind::Material);
    change.state = CUE_VISUAL_FAILED;
    if (id.has_value())
    {
        // ResourceManager の Queue が埋まっている場合も次の更新で再投入する
        change.candidate.definition.dependencies.push_back(*id.try_value());
        change.state = CUE_VISUAL_LOADING;
    }
    return R::success(change.state);
}

Result<bool> SceneStreaming::publish_visual(VisualChange &a_change, MeshRendererComponent &a_mesh)
{
    using R = Result<bool>;
    auto &request = a_change.candidate;
    if (m_preparedAssets && m_preparedAssets->request != &request)
    {
        return R::success(false);
    }
    std::string slot;
    if (a_change.slot >= 0)
    {
        // Play の起動時は Editor が Model を持つ。初回の割当時のみ CPU 定義も非同期で求める
        const auto model = std::ranges::find_if(m_published.models, [&](const auto &a_model)
                                                { return a_model->asset.assetId == a_mesh.mesh_id(); });
        std::shared_ptr<const ModelResource> resource;
        if (model != m_published.models.end())
        {
            resource = *model;
        }
        else
        {
            if (request.dependencies.empty())
            {
                const auto id = AssetId::parse(a_mesh.mesh_id(), AssetKind::Model);
                if (!id.has_value())
                {
                    return R::failure(*id.try_error());
                }
                auto pending = m_assets.request(*id.try_value());
                if (!pending.has_value())
                {
                    return R::failure(*pending.try_error());
                }
                request.dependencies.push_back(pending.take_value());
            }
            auto modelResult = request.dependencies.front().poll();
            if (!modelResult.has_value())
            {
                return R::failure(*modelResult.try_error());
            }
            if (!*modelResult.try_value())
            {
                return R::success(false);
            }
            const auto *loaded = std::get_if<std::shared_ptr<const ModelResource>>(&**modelResult.try_value());
            if (!loaded)
            {
                return R::failure({ErrorCategory::InvalidState, "VisualChange.slot_model"});
            }
            resource = *loaded;
        }
        if (!resource || resource->asset.assetId != a_mesh.mesh_id() ||
            static_cast<std::size_t>(a_change.slot) >= resource->asset.materialSlots.size())
        {
            return R::failure({ErrorCategory::InvalidArgument, "VisualChange.slot"});
        }
        slot = resource->asset.materialSlots[a_change.slot].id;
    }

    // 更新待ちの間に別の Script が変更した色やアニメーションを古い値で戻さない
    const bool asynchronous = m_config.prepareAssets.begin && m_config.prepareAssets.poll &&
                              m_config.prepareAssets.commit && m_config.prepareAssets.cancel;
    if (asynchronous)
    {
        auto ready = prepare_assets(request);
        if (!ready.has_value() || !*ready.try_value())
        {
            return ready;
        }
    }
    auto staged = a_mesh;
    if (a_change.slot < 0 && staged.mesh_id() == request.assets.models.front()->asset.assetId)
    {
        // 同一 ID でも特定 Mesh から全体への交換がある。退役する Slot と Component の値を同期する
        for (const auto &overrideSlot : a_mesh.live_slots())
        {
            auto reset = staged.set_live_slot(overrideSlot.slotId, {});
            if (!reset.has_value())
            {
                return R::failure(*reset.try_error());
            }
        }
    }
    auto updated =
        a_change.slot < 0
            ? staged.set_mesh_id(request.assets.models.front()->asset.assetId)
            : staged.set_live_slot(slot, a_change.clearing
                                             ? std::string_view{}
                                             : std::string_view(request.assets.materials.front()->material.assetId));
    if (!updated.has_value())
    {
        return R::failure(*updated.try_error());
    }
    if (asynchronous && m_preparedAssets)
    {
        auto commit = m_config.prepareAssets.commit();
        if (!commit.has_value())
        {
            return R::failure(*commit.try_error());
        }
        m_published = std::move(m_preparedAssets->assets);
        m_preparedAssets.reset();
    }
    else if (!asynchronous)
    {
        auto result = publish(&request);
        if (!result.has_value())
        {
            return R::failure(*result.try_error());
        }
    }
    static_assert(std::is_nothrow_move_assignable_v<MeshRendererComponent>);
    a_mesh = std::move(staged);
    a_change.active = std::move(request.assets);
    request = {};
    a_change.state = a_change.clearing ? CUE_VISUAL_IDLE : CUE_VISUAL_APPLIED;
    if (a_change.slot < 0)
    {
        // Slot 番号は置換前 Model に属する。旧要求を別の Model へ流用しない
        for (auto &other : m_visualChanges)
        {
            if (other.target == a_change.target && other.slot >= 0)
            {
                finish(other.candidate, CUE_SCRIPT_ASSET_CANCELLED);
                other.active = {};
                other.state = CUE_VISUAL_IDLE;
            }
        }
    }
    return R::success(true);
}

Result<void> SceneStreaming::advance_visuals(World &a_world)
{
    for (auto it = m_visualChanges.begin(); it != m_visualChanges.end();)
    {
        auto &change = *it;
        auto alive = a_world.is_alive(change.target);
        if (!alive.has_value())
        {
            return Result<void>::failure(*alive.try_error());
        }
        auto mesh = *alive.try_value() ? a_world.find_component<MeshRendererComponent>(change.target)
                                       : Result<MeshRendererComponent *>::success(nullptr);
        if (!*alive.try_value() || !mesh.has_value() || !*mesh.try_value())
        {
            // Entity の番号が再利用されても旧要求を後継に引き渡さない
            finish(change.candidate, CUE_SCRIPT_ASSET_CANCELLED);
            m_retireVisuals |= !change.active.models.empty() || !change.active.materials.empty();
            it = m_visualChanges.erase(it);
            continue;
        }
        ++it;
        auto &request = change.candidate;
        if (change.state == CUE_VISUAL_LOADING)
        {
            if (!request.dependencyIndex)
            {
                auto pending = m_assets.request(request.definition.dependencies.front());
                if (!pending.has_value())
                {
                    if (!retry_later(*pending.try_error()))
                    {
                        change.state = CUE_VISUAL_FAILED;
                    }
                    continue;
                }
                request.file = pending.take_value();
                ++request.dependencyIndex;
            }
            auto loaded = request.file.poll();
            if (loaded.has_value() && !*loaded.try_value())
            {
                continue;
            }
            auto *model =
                loaded.has_value() ? std::get_if<std::shared_ptr<const ModelResource>>(&**loaded.try_value()) : nullptr;
            auto *material = loaded.has_value()
                                 ? std::get_if<std::shared_ptr<const MaterialResource>>(&**loaded.try_value())
                                 : nullptr;
            if (change.slot < 0 && model && *model && (*model)->mesh)
            {
                request.assets.models.push_back(*model);
                if ((*model)->material)
                {
                    request.assets.materials.push_back((*model)->material);
                }
                for (const auto &entry : (*model)->materials)
                {
                    if (entry)
                    {
                        request.assets.materials.push_back(entry);
                    }
                }
            }
            else if (change.slot >= 0 && material && *material)
            {
                request.assets.materials.push_back(*material);
            }
            else
            {
                finish(request, CUE_SCRIPT_ASSET_FAILED);
                change.state = CUE_VISUAL_FAILED;
                continue;
            }
            request.file = {};
            change.state = CUE_VISUAL_CPU_READY;
            continue;
        }
        if (change.state == CUE_VISUAL_CPU_READY)
        {
            change.state = CUE_VISUAL_GPU_PENDING;
            continue;
        }
        if (change.state == CUE_VISUAL_GPU_PENDING)
        {
            auto published = publish_visual(change, **mesh.try_value());
            if (!published.has_value() && !retry_later(*published.try_error()))
            {
                finish(request, CUE_SCRIPT_ASSET_FAILED, *published.try_error());
                change.state = CUE_VISUAL_FAILED;
            }
        }
    }
    if (m_retireVisuals && !m_preparedAssets)
    {
        auto retired = publish(nullptr, true);
        if (retired.has_value())
        {
            m_retireVisuals = false;
        }
        else if (!retry_later(*retired.try_error()))
        {
            return retired;
        }
    }
    return Result<void>::success();
}
} // namespace cue
