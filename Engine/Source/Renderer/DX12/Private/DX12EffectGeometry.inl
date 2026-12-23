// DX12SceneRenderer.cpp の内部型だけを借用し、GPU へ渡す列は独立して所有する
struct EffectParticleVertex final
{
    math::float3 position;
    math::float3 normal;
    math::float2 uv;
};

static_assert(sizeof(EffectParticleVertex) == 8 * sizeof(float));

/// @brief Offset は ByteAddressBuffer 内のバイト位置。Index が空なら従来の手続き形状を使う
struct EffectGeometryBinding final
{
    std::uint32_t indexOffset = 0;
    std::uint32_t vertexOffset = 0;
    std::uint32_t indexCount = 0;
    std::array<float, 4> tint{1, 1, 1, 1};
    std::uint32_t textureIndex = 0;
};

/// @brief Frame 枠ごとに GPU 参照中の粒子形状を所有し、Material の変更では頂点を再転送しない
class EffectGeometryCache final
{
    struct Geometry final
    {
        // Material が変わっても同じ形状なら MeshData が共有される。過去の世代を延命しない
        std::weak_ptr<const MeshData> source;
        EffectGeometryBinding binding;
    };
    using geometryMap = std::map<std::string, Geometry, std::less<>>;

  public:
    /// @brief 当該 Frame の Fence 完了後だけ呼ぶ。同じ Model を使う Emitter は頂点列を共有する
    [[nodiscard]] Result<void> prepare(ID3D12Device &a_device, std::span<const RenderEffectEmitter> a_emitters,
                                       std::shared_ptr<const sceneMeshSet> a_meshes,
                                       std::shared_ptr<const dx12::SceneMaterialSet> a_materials)
    {
        if (!a_meshes || !a_materials || a_emitters.size() > m_bindings.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.effect_assets"});
        }
        try
        {
            if (!m_buffer || needs_update(*a_meshes, a_emitters))
            {
                auto updated = rebuild(a_device, *a_meshes, a_emitters);
                if (!updated.has_value())
                {
                    return updated;
                }
            }
            // 各 Frame の Material 表は別世代になり得る。色と Descriptor 番号は毎回解決する
            for (std::size_t i = 0; i < a_emitters.size(); ++i)
            {
                const auto &emitter = a_emitters[i];
                auto &binding = m_bindings[i];
                binding = {};
                const auto *material = &emitter.materialAssetId;
                if (emitter.modelAssetId && emitter.renderMode == EffectRenderMode::Mesh)
                {
                    const auto &id = *emitter.modelAssetId;
                    binding = m_geometry.at(id).binding;
                    // 粒子は 1 Emitter につき 1 Material。上書きがなければ先頭の割当済み Slot を共通で使う
                    if (!*material)
                    {
                        for (const auto &section : a_meshes->at(id).sections)
                        {
                            if (section.materialAssetId)
                            {
                                material = &section.materialAssetId;
                                break;
                            }
                        }
                    }
                }
                if (*material)
                {
                    const auto entry = a_materials->ids.find(**material);
                    if (entry == a_materials->ids.end() || entry->second >= a_materials->values.size())
                    {
                        return Result<void>::failure(
                            {ErrorCategory::InvalidArgument, "SceneRenderer.effect_material:" + **material});
                    }
                    const auto &surface = a_materials->values[entry->second];
                    binding.tint = surface.baseColor;
                    binding.textureIndex = surface.textureIndex;
                }
                // Texture 単独指定は Base Color の色を維持し、画像だけを上書きする
                if (emitter.textureAssetId)
                {
                    const auto entry = a_materials->ids.find(*emitter.textureAssetId);
                    if (entry == a_materials->ids.end() || entry->second >= a_materials->values.size())
                    {
                        return Result<void>::failure(
                            {ErrorCategory::InvalidArgument, "SceneRenderer.effect_texture:" + *emitter.textureAssetId});
                    }
                    binding.textureIndex = a_materials->values[entry->second].textureIndex;
                }
            }
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "SceneRenderer.effect_geometry_allocation"});
        }
    }

    /// @brief prepare 成功時の Emitter 順で、次の prepare まで借用する
    [[nodiscard]] const EffectGeometryBinding &at(std::size_t a_index) const noexcept
    {
        return m_bindings[a_index];
    }

    /// @brief prepare 成功後から当該 Frame の Fence 完了まで描画用 SRV を借用する
    [[nodiscard]] const dx12::DX12GpuResource &buffer() const noexcept
    {
        return *m_buffer;
    }

  private:
    /// @brief 未登録・差し替え・解放済みの形状がある時だけ再構築する
    [[nodiscard]] bool needs_update(const sceneMeshSet &a_meshes,
                                    std::span<const RenderEffectEmitter> a_emitters) const
    {
        for (const auto &[id, value] : m_geometry)
        {
            const auto source = a_meshes.find(id);
            if (source == a_meshes.end() || !source->second.geometry || !source->second.geometry->source ||
                source->second.geometry->source != value.source.lock())
            {
                return true;
            }
        }
        return std::ranges::any_of(a_emitters, [&](const RenderEffectEmitter &a_emitter)
        {
            return a_emitter.renderMode == EffectRenderMode::Mesh && a_emitter.modelAssetId &&
                   !m_geometry.contains(*a_emitter.modelAssetId);
        });
    }

    /// @brief 検証済み TriangleList の Index を 32 bit に統一し、頂点属性を Shader と同じ順序で転送する
    [[nodiscard]] static Result<void> write_mesh(dx12::DX12GpuResource &a_buffer, const MeshData &a_mesh,
                                                 const EffectGeometryBinding &a_binding)
    {
        const auto positions = a_mesh.positions();
        const auto normals = a_mesh.normals();
        const auto uv = a_mesh.uv0();
        std::vector<EffectParticleVertex> vertices;
        vertices.reserve(positions.size());
        for (std::size_t i = 0; i < positions.size(); ++i)
        {
            vertices.push_back({positions[i], normals.empty() ? math::float3{0, 1, 0} : normals[i],
                                uv.empty() ? math::float2{} : uv[i]});
        }
        auto written = a_buffer.write(a_binding.vertexOffset, std::as_bytes(std::span{vertices}));
        if (!written.has_value())
        {
            return written;
        }
        if (const auto narrow = a_mesh.indices16(); !narrow.empty())
        {
            const std::vector<std::uint32_t> indices(narrow.begin(), narrow.end());
            return a_buffer.write(a_binding.indexOffset, std::as_bytes(std::span{indices}));
        }
        return a_buffer.write(a_binding.indexOffset, std::as_bytes(a_mesh.indices32()));
    }

    /// @brief バッファの全範囲が 32 bit で表せることを確認し、書込成功後にのみ世代を差し替える
    [[nodiscard]] Result<void> rebuild(ID3D12Device &a_device, const sceneMeshSet &a_meshes,
                                       std::span<const RenderEffectEmitter> a_emitters)
    {
        geometryMap next;
        std::uint64_t bytes = 0;
        for (const auto &emitter : a_emitters)
        {
            if (emitter.renderMode != EffectRenderMode::Mesh || !emitter.modelAssetId ||
                next.contains(*emitter.modelAssetId))
            {
                continue;
            }
            const auto &id = *emitter.modelAssetId;
            const auto source = a_meshes.find(id);
            if (source == a_meshes.end() || !source->second.geometry || !source->second.geometry->source)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.effect_model:" + id});
            }
            const auto &mesh = source->second.geometry->source;
            const auto vertexStart = bytes + mesh->index_count() * sizeof(std::uint32_t);
            const auto end = vertexStart + mesh->positions().size() * sizeof(EffectParticleVertex);
            if (end > (std::numeric_limits<std::uint32_t>::max)())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneRenderer.effect_geometry_size"});
            }
            auto &entry = next[id];
            entry.source = mesh;
            entry.binding.indexOffset = static_cast<std::uint32_t>(bytes);
            entry.binding.vertexOffset = static_cast<std::uint32_t>(vertexStart);
            entry.binding.indexCount = mesh->index_count();
            bytes = end;
        }

        // 手続き形状のみでも t8 は有効な SRV を要求する。Shader は Index が空なら読み取らない
        auto buffer = dx12::DX12GpuResource::create_buffer(a_device,
            {bytes == 0 ? sizeof(std::uint32_t) : bytes, GpuMemoryUsage::Upload}, L"CueEngine Effect Geometry");
        if (!buffer.has_value())
        {
            return Result<void>::failure(*buffer.try_error());
        }
        for (const auto &[id, entry] : next)
        {
            auto written = write_mesh(**buffer.try_value(), *a_meshes.at(id).geometry->source, entry.binding);
            if (!written.has_value())
            {
                return written;
            }
        }
        m_geometry = std::move(next);
        m_buffer = buffer.take_value();
        return Result<void>::success();
    }

    std::array<EffectGeometryBinding, k_maxViewEffectEmitters> m_bindings{};
    geometryMap m_geometry;
    std::unique_ptr<dx12::DX12GpuResource> m_buffer;
};
