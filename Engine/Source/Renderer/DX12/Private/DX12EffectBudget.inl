// DX12SceneRenderer.cpp 内の ParticleGraph と Mesh 用の平面テストを共有する
struct EffectBudgetCamera final
{
    math::double3 position;
    math::float4x4 viewProjection;
};

/// @brief 描画時と同じ投影を使う。View の拡縮を距離に混ぜないよう、カメラ原点を World に戻す
[[nodiscard]] std::optional<EffectBudgetCamera> effect_budget_camera(const RenderCameraData &a_camera, float a_aspect)
{
    const auto projection =
        math::perspective_rh_zo(a_camera.verticalFovRadians, a_aspect, a_camera.nearClip, a_camera.farClip);
    const auto inverse = inverse_view_basis(a_camera.view);
    if (!projection.has_value() || !inverse.has_value())
    {
        return std::nullopt;
    }
    const auto &t = a_camera.view.values[3];
    const auto eye = math::transform_direction(math::double3{-t[0], -t[1], -t[2]}, *inverse.try_value());
    const auto vp = a_camera.view * *projection.try_value();
    if (!eye.has_value() || !math::is_finite(*eye.try_value()) || !math::is_finite(vp))
    {
        return std::nullopt;
    }
    return EffectBudgetCamera{*eye.try_value(), vp};
}

/// @brief どちらかの View で必要なら残す。明示した境界球がない軌跡は発生原点だけで視錐台から除外しない
[[nodiscard]] double effect_view_distance(const RenderEffectEmitter &a_emitter,
                                          std::span<const EffectBudgetCamera> a_cameras) noexcept
{
    if (a_cameras.empty())
    {
        return 0;
    }
    const auto &origin = a_emitter.origin;
    const MeshSphere bounds{{origin.x, origin.y, origin.z}, a_emitter.advanced.boundsRadius};
    double nearest = (std::numeric_limits<double>::infinity)();
    for (const auto &camera : a_cameras)
    {
        if (bounds.radius > 0 && outside_frustum(bounds, camera.viewProjection))
        {
            continue;
        }
        const auto distance = math::length(bounds.center - camera.position) - bounds.radius;
        nearest = (std::min)(nearest, (std::max)(0.0, distance));
    }
    return nearest;
}

/// @brief LOD は最小 1 個まで線形に減らす。最後の粒子を消す距離は別に設定できる
[[nodiscard]] std::uint32_t effect_lod_count(const RenderEffectEmitter &a_emitter, double a_distance) noexcept
{
    const auto &settings = a_emitter.advanced;
    if (!std::isfinite(a_distance) || (settings.maxDistance > 0 && a_distance > settings.maxDistance))
    {
        return 0;
    }
    if (a_emitter.count <= 1 || settings.lodEnd <= settings.lodStart || a_distance <= settings.lodStart)
    {
        return a_emitter.count;
    }
    const double ratio = (settings.lodEnd - a_distance) / (double(settings.lodEnd) - settings.lodStart);
    return static_cast<std::uint32_t>((std::max)(1.0, std::ceil(a_emitter.count * ratio)));
}

struct EffectAllocation final
{
    std::size_t source = k_maxViewEffectEmitters;
    std::uint32_t requested = 0;
    std::uint32_t granted = 0;
    double distance = 0;
};

/// @brief 子の発生に必要な親粒子を先に見積もる。同じ発生元を参照する兄弟は確保済みの枠を共有する
[[nodiscard]] bool reserve_effect_chain(std::span<const RenderEffectEmitter> a_emitters,
                                        std::span<EffectAllocation> a_slots, std::size_t a_index, std::uint32_t a_count,
                                        std::uint32_t &a_remaining, bool a_commit) noexcept
{
    auto remaining = a_remaining;
    for (std::size_t depth = 0; depth < a_emitters.size(); ++depth)
    {
        auto &slot = a_slots[a_index];
        if (a_count <= slot.granted)
        {
            break;
        }
        const auto &emitter = a_emitters[a_index];
        const auto additional = a_count - slot.granted;
        if (a_count > emitter.count || additional > remaining)
        {
            return false;
        }
        remaining -= additional;
        if (a_commit)
        {
            slot.granted = a_count;
        }
        if (!emitter.eventSourceKey)
        {
            break;
        }
        if (slot.source >= a_emitters.size() || !emitter.advanced.childCount || depth + 1 == a_emitters.size())
        {
            return false;
        }
        // GPU は親一つにつき childCount 個を連続して割り当てる
        a_count = 1 + (a_count - 1) / emitter.advanced.childCount;
        a_index = slot.source;
    }
    if (a_commit)
    {
        a_remaining = remaining;
    }
    return true;
}

/// @brief Compute 直前の描画用コピーにだけ予算を適用する。Preview はゲームの割当を消費しない
void limit_effect_particles(const ParticleGraph &a_graph, const FrameGraphContext &a_context, bool a_preview,
                            std::vector<RenderEffectEmitter> &a_emitters)
{
    const auto &views = a_graph.scene->scene->active->views;
    auto remaining = a_preview ? k_maxViewEffectParticles : views.effectParticleBudget;
    if (effect_particle_count(a_emitters) <= remaining &&
        std::ranges::none_of(a_emitters,
                             [](const auto &a_item)
                             {
                                 const auto &settings = a_item.advanced;
                                 return settings.boundsRadius > 0 || settings.maxDistance > 0 || settings.lodEnd > 0;
                             }))
    {
        return;
    }

    std::array<EffectBudgetCamera, k_viewCount> cameras{};
    std::size_t cameraCount = 0;
    const auto viewCount = a_preview ? 1u : a_graph.scene->view_count();
    for (std::size_t index = 0; index < viewCount; ++index)
    {
        const auto view = a_preview ? k_effectPreviewIndex : index;
        if (const auto *camera = effect_camera(a_graph, view))
        {
            const auto prepared = effect_budget_camera(*camera, a_graph.scene->view_aspect(view, a_context));
            if (!prepared)
            {
                // 変換できない View に映る可能性があるため、距離と視錐台の選別だけを見送る
                cameraCount = 0;
                break;
            }
            cameras[cameraCount++] = *prepared;
        }
    }

    // 公開時に個数検査済みの Emitter に対してのみ、固定長の作業領域を使用する
    std::array<EffectAllocation, k_maxViewEffectEmitters> slots{};
    std::array<std::size_t, k_maxViewEffectEmitters> order{};
    for (std::size_t i = 0; i < a_emitters.size(); ++i)
    {
        const auto &emitter = a_emitters[i];
        auto &slot = slots[i];
        order[i] = i;
        slot.distance = effect_view_distance(emitter, std::span(cameras).first(cameraCount));
        slot.requested = effect_lod_count(emitter, slot.distance);
        if (emitter.eventSourceKey)
        {
            const auto source =
                std::ranges::find(a_emitters, emitter.eventSourceKey, &RenderEffectEmitter::instanceKey);
            slot.source = static_cast<std::size_t>(source - a_emitters.begin());
        }
    }
    const auto ranked = std::span(order).first(a_emitters.size());
    std::ranges::sort(ranked,
                      [&](std::size_t a_left, std::size_t a_right)
                      {
                          const auto left = a_emitters[a_left].advanced.priority;
                          const auto right = a_emitters[a_right].advanced.priority;
                          if (left != right)
                          {
                              return left > right;
                          }
                          return std::tie(slots[a_left].distance, a_left) < std::tie(slots[a_right].distance, a_right);
                      });
    for (const auto index : ranked)
    {
        auto &slot = slots[index];
        if (remaining == 0 || slot.requested <= slot.granted)
        {
            continue;
        }
        auto low = slot.granted;
        auto high = (std::min)(slot.requested, slot.granted + remaining);
        if (!a_emitters[index].eventSourceKey)
        {
            remaining -= high - low;
            slot.granted = high;
            continue;
        }
        // 複数段の発生元を含むときだけ、予算を超えない最大の子粒子数を求める
        while (low < high)
        {
            const auto count = low + (high - low + 1) / 2;
            if (reserve_effect_chain(a_emitters, slots, index, count, remaining, false))
            {
                low = count;
            }
            else
            {
                high = count - 1;
            }
        }
        if (low > slot.granted)
        {
            // 見積りからこの位置までに他の割当は発生しない
            static_cast<void>(reserve_effect_chain(a_emitters, slots, index, low, remaining, true));
        }
    }
    // 予算決定のための順序を、描画・履歴の順序へ持ち込まない
    for (std::size_t i = 0; i < a_emitters.size(); ++i)
    {
        a_emitters[i].count = slots[i].granted;
    }
    std::erase_if(a_emitters, [](const auto &a_item) { return a_item.count == 0; });
}
