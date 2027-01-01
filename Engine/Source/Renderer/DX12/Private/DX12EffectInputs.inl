// DX12SceneRenderer.cpp のフレーム枠が所有する。GPU の数値形式は SceneParticles.hlsl と対応する
/// @brief 親の Compute を子より先に提出する。不在の親や循環に属する粒子は発生させない
void order_effect_events(std::vector<RenderEffectEmitter> &a_emitters)
{
    std::size_t begin = 0;
    while (begin < a_emitters.size())
    {
        const auto first = a_emitters.begin() + begin;
        const auto ready = std::find_if(first, a_emitters.end(), [&](const auto &a_entry)
        {
            return a_entry.advanced.trigger == EffectTrigger::None ||
                   (a_entry.eventSourceKey && std::find_if(a_emitters.begin(), first, [&](const auto &a_prior)
                    { return a_prior.instanceKey == a_entry.eventSourceKey; }) != first);
        });
        if (ready == a_emitters.end())
        {
            a_emitters.resize(begin);
            break;
        }
        std::rotate(first, ready, ready + 1);
        ++begin;
    }
}

/// @brief 深度衝突と Preview 床で、画面から World へ戻す同じ行列を使う
[[nodiscard]] Result<math::float4x4> inverse_effect_view_projection(const math::float4x4 &a_view,
                                                                   const math::float4x4 &a_projection)
{
    using R = Result<math::float4x4>;
    // View はアフィン変換。平行移動が投影の深度成分に混じる前に、基底と投影を別々に検証する
    if (a_view.values[0][3] != 0 || a_view.values[1][3] != 0 || a_view.values[2][3] != 0 ||
        a_view.values[3][3] != 1)
    {
        return R::failure({ErrorCategory::InvalidArgument, "Effect.view.affine"});
    }
    auto basis = inverse_view_basis(a_view);
    if (!basis.has_value())
    {
        return R::failure(*basis.try_error());
    }
    math::double4x4 projection;
    for (std::size_t row = 0; row < 4; ++row)
    {
        std::ranges::copy(a_projection.values[row], projection.values[row].begin());
    }
    const auto inverseProjection = math::inverse(projection);
    if (!inverseProjection.has_value())
    {
        return R::failure(*inverseProjection.try_error());
    }
    // 行ベクトルなので投影、平行移動、基底の順に戻す。GPU 向けの丸めは最後の一度だけ行う
    const auto &offset = a_view.values[3];
    const auto translation = math::translation_matrix(math::double3{-offset[0], -offset[1], -offset[2]});
    const auto world = *inverseProjection.try_value() * (translation * *basis.try_value());
    math::float4x4 result;
    for (std::size_t row = 0; row < 4; ++row)
    {
        for (std::size_t column = 0; column < 4; ++column)
        {
            const auto value = world.values[row][column];
            if (!std::isfinite(value) || std::abs(value) > (std::numeric_limits<float>::max)())
            {
                return R::failure({ErrorCategory::InvalidArgument, "Effect.inverse_view_projection.range"});
            }
            result.values[row][column] = static_cast<float>(value);
        }
    }
    return R::success(result);
}

/// @brief GPU で参照する寿命曲線、アトラス、形状、生成元と組み合わせる照明の確定値
struct EffectInputs final
{
    EffectGeometryCache geometry;
    std::unique_ptr<dx12::DX12GpuResource> buffer;
    std::vector<std::uint32_t> words;
    std::array<std::uint32_t, k_maxViewEffectEmitters> offsets{};
    std::array<std::uint32_t, k_maxViewEffectEmitters> vertexCounts{};
    std::uint32_t maxVertices = 0;
    std::size_t depthView = 0;

    /// @brief 構造体のパディングに依存しない 4 DWORD 単位の設定と可変長の LUT を作る
    Result<void> prepare(const ParticleGraph &a_graph, const FrameGraphContext &a_context, bool a_preview,
                         std::span<const RenderEffectEmitter> a_emitters)
    {
        const auto &active = *a_graph.scene->scene->active;
        const auto &views = active.views;
        auto &device = *a_graph.scene->scene->resources->device.device();
        auto ready = geometry.prepare(device, a_emitters, active.meshAssets, active.materials);
        if (!ready.has_value())
        {
            return ready;
        }
        words.clear();
        words.resize(40);
        // Scene/Game で共有する衝突は表示中のゲームカメラを優先する。Preview は Y=0 の床を使う
        depthView = !a_preview && a_graph.scene->view_count() > 1 && effect_camera(a_graph, 1) ? 1 : 0;
        if (const auto *camera = effect_camera(a_graph, a_preview ? k_effectPreviewIndex : depthView))
        {
            auto projection = math::perspective_rh_zo(camera->verticalFovRadians,
                a_graph.scene->view_aspect(a_preview ? k_effectPreviewIndex : depthView, a_context),
                camera->nearClip, camera->farClip);
            if (!projection.has_value())
            {
                return Result<void>::failure(*projection.try_error());
            }
            const auto vp = camera->view * *projection.try_value();
            auto inverse = inverse_effect_view_projection(camera->view, *projection.try_value());
            if (!inverse.has_value())
            {
                return Result<void>::failure(*inverse.try_error());
            }
            using matrixWords = std::array<std::uint32_t, 16>;
            std::ranges::copy(std::bit_cast<matrixWords>(pack_scene_matrix(vp)), words.begin());
            std::ranges::copy(std::bit_cast<matrixWords>(pack_scene_matrix(inverse.take_value())), words.begin() + 16);
            words[32] = a_preview ? a_context.width() : a_graph.scene->current.views[depthView].width;
            words[33] = a_preview ? a_context.height() : a_graph.scene->current.views[depthView].height;
            words[34] = a_preview ? 0u : 1u;
        }
        const auto bits = [](float a_value) { return std::bit_cast<std::uint32_t>(a_value); };
        if (std::ranges::any_of(a_emitters, [](const auto &a_item) { return a_item.advanced.lighting > 0; }))
        {
            // 粒子の受光は両面の近似。平行光は全体に、点・スポットは位置で減衰させて適用
            const auto ambient = active.snapshot.ambientLight.value_or(RenderAmbientLight{});
            const float base = views.effectPreview.ambient;
            auto light = a_preview ? math::float3{base, base, base} : ambient.color * ambient.intensity;
            if (!a_preview)
            {
                for (const auto &sun : active.snapshot.directionalLights)
                {
                    light = light + sun.color * sun.intensity;
                }
            }
            words[36] = bits(light.x);
            words[37] = bits(light.y);
            words[38] = bits(light.z);
            const auto &points = a_preview ? views.effectPreviewLights : active.snapshot.pointLights;
            const auto &spots = a_preview ? views.effectPreviewSpotLights : active.snapshot.spotLights;
            words[35] = static_cast<std::uint32_t>(points.size() + spots.size());
            const auto addLight = [&](const auto &a_light, math::float3 a_direction, float a_inner, float a_outer)
            {
                const auto &p = a_light.position;
                const auto color = a_light.color * a_light.intensity;
                words.insert(words.end(), {bits(p.x), bits(p.y), bits(p.z), bits(a_light.range),
                    bits(color.x), bits(color.y), bits(color.z), bits(a_inner), bits(a_direction.x),
                    bits(a_direction.y), bits(a_direction.z), bits(a_outer)});
            };
            for (const auto &point : points)
            {
                addLight(point, {}, 0, -1);
            }
            for (const auto &spot : spots)
            {
                addLight(spot, spot.direction, spot.cosInnerAngle, spot.cosOuterAngle);
            }
        }
        maxVertices = 0;
        for (std::size_t i = 0; i < a_emitters.size(); ++i)
        {
            const auto &emitter = a_emitters[i];
            const auto &advanced = emitter.advanced;
            const auto &shape = geometry.at(i);
            std::uint32_t first = 0;
            std::uint32_t sourceCount = 0;
            if (emitter.eventSourceKey)
            {
                for (const auto &prior : a_emitters.first(i))
                {
                    if (prior.instanceKey == emitter.eventSourceKey)
                    {
                        sourceCount = prior.count;
                        break;
                    }
                    first += prior.count;
                }
            }
            const bool strand = emitter.renderMode == EffectRenderMode::Ribbon ||
                emitter.renderMode == EffectRenderMode::Trail || emitter.renderMode == EffectRenderMode::Beam;
            vertexCounts[i] = emitter.renderMode == EffectRenderMode::Mesh ? (shape.indexCount ? shape.indexCount : 12u) :
                strand ? 6u * advanced.segments : 6u;
            maxVertices = (std::max)(maxVertices, vertexCounts[i]);
            offsets[i] = static_cast<std::uint32_t>(words.size() * sizeof(std::uint32_t));
            const auto flags = (advanced.depthCollision ? 1u : 0u) | (advanced.worldSpace ? 2u : 0u);
            words.insert(words.end(), {
                offsets[i] + 96u, emitter.lifetimeTable.empty() ? 4u : k_effectLutSize, flags, bits(advanced.restitution),
                advanced.columns, advanced.rows, bits(advanced.fps), advanced.loopAtlas ? 1u : 0u,
                first, sourceCount, static_cast<std::uint32_t>(advanced.trigger), advanced.childCount,
                shape.indexOffset, shape.vertexOffset, shape.indexCount, advanced.segments,
                bits(advanced.trailSeconds), bits(advanced.beamNoise), bits(advanced.beamFrequency), bits(advanced.endWidth),
                bits(advanced.softDistance), bits(advanced.distortion), bits(advanced.lighting), 0u});
            if (emitter.lifetimeTable.empty())
            {
                for (std::size_t sample = 0; sample < 4; ++sample)
                {
                    const auto &tint = emitter.particleGradient[sample];
                    words.insert(words.end(), {bits(tint[0]), bits(tint[1]), bits(tint[2]), bits(tint[3]),
                                               bits(emitter.particleSizeCurve[sample])});
                }
            }
            else
            {
                for (const auto &row : emitter.lifetimeTable)
                {
                    for (float value : row)
                    {
                        words.push_back(bits(value));
                    }
                }
            }
        }
        const auto bytes = std::as_bytes(std::span{words});
        if (!buffer || buffer->resource()->GetDesc().Width < bytes.size())
        {
            auto created = dx12::DX12GpuResource::create_buffer(device,
                {std::bit_ceil(bytes.size()), GpuMemoryUsage::Upload}, L"CueEngine Effect Inputs");
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            buffer = created.take_value();
        }
        return buffer->write(0, bytes);
    }
};
