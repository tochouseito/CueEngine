#include "RetainedResourceCache.h"

#include <algorithm>
#include <new>
#include <set>
#include <type_traits>

namespace cue::detail
{
namespace
{
/// @brief 共有参照をたどり、同じ不変資源と DDS 領域を一度だけ CPU 保持量へ加える
[[nodiscard]] std::size_t retained_size(const resourceValue &a_value, std::set<const void *> &a_seen)
{
    const auto texture_size = [&](const TextureResource *a_texture)
    {
        if (!a_texture || !a_seen.insert(a_texture).second)
        {
            return std::size_t{0};
        }
        std::size_t bytes = sizeof(TextureResource) + a_texture->assetId.size();
        const auto &data = a_texture->data;
        if (data.ddsBytes)
        {
            if (a_seen.insert(data.ddsBytes.get()).second)
            {
                bytes += data.ddsBytes->size();
            }
        }
        else
        {
            bytes += data.bytes.size();
        }
        return bytes;
    };
    const auto material_size = [&](const MaterialResource *a_material)
    {
        if (!a_material || !a_seen.insert(a_material).second)
        {
            return std::size_t{0};
        }
        std::size_t bytes =
            sizeof(MaterialResource) + a_material->material.assetId.size() + a_material->material.source.utf8().size();
        if (a_material->material.baseColorTexture)
        {
            bytes += a_material->material.baseColorTexture->size();
        }
        if (a_material->material.metallicRoughnessTexture)
        {
            bytes += a_material->material.metallicRoughnessTexture->size();
        }
        bytes += texture_size(a_material->texture.get());
        bytes += texture_size(a_material->metallicRoughnessTexture.get());
        const auto &surface = a_material->material.surface;
        for (const auto *id : {&surface.normalTexture, &surface.emissiveTexture, &surface.occlusionTexture,
                               &surface.anisotropyTexture, &surface.coatNormalTexture})
        {
            if (*id)
            {
                bytes += (*id)->size();
            }
        }
        bytes += texture_size(a_material->normalTexture.get());
        bytes += texture_size(a_material->emissiveTexture.get());
        bytes += texture_size(a_material->occlusionTexture.get());
        bytes += texture_size(a_material->anisotropyTexture.get());
        bytes += texture_size(a_material->coatNormalTexture.get());
        return bytes;
    };
    return std::visit(
        [&](const auto &a_resource) -> std::size_t
        {
            using T = typename std::decay_t<decltype(a_resource)>::element_type;
            if (!a_resource)
            {
                return 0;
            }
            if constexpr (std::is_same_v<T, const TextureResource>)
            {
                return texture_size(a_resource.get());
            }
            else if constexpr (std::is_same_v<T, const MaterialResource>)
            {
                return material_size(a_resource.get());
            }
            else if constexpr (std::is_same_v<T, const EffectResource>)
            {
                if (!a_seen.insert(a_resource.get()).second)
                {
                    return 0;
                }
                const auto definitionSize = [](const EffectAsset &a_effect)
                {
                    std::size_t size = sizeof(EffectResource) + a_effect.assetId.size() + a_effect.source.utf8().size();
                    for (const auto &emitter : a_effect.emitters)
                    {
                        size += sizeof(EffectEmitterDesc) + emitter.name.size() + emitter.node.assetId.size();
                        for (const auto *id :
                             {&emitter.textureAssetId, &emitter.modelAssetId, &emitter.materialAssetId})
                        {
                            if (*id)
                            {
                                size += (*id)->size();
                            }
                        }
                        for (const auto &module : emitter.modules)
                        {
                            size += sizeof(EffectModule) + module.parameter.size() +
                                    module.keys.size() * sizeof(EffectKey) +
                                    module.graph.size() * sizeof(EffectExpression);
                        }
                    }
                    return size;
                };
                std::size_t bytes = definitionSize(a_resource->asset);
                for (const auto &child : a_resource->childEffects)
                {
                    bytes += definitionSize(child.asset);
                }
                for (const auto &texture : a_resource->textures)
                {
                    bytes += sizeof(texture) + texture_size(texture.get());
                }
                for (const auto &model : a_resource->models)
                {
                    bytes += sizeof(model) + retained_size(resourceValue{model}, a_seen);
                }
                for (const auto &material : a_resource->materials)
                {
                    bytes += sizeof(material) + material_size(material.get());
                }
                return bytes;
            }
            else if constexpr (std::is_same_v<T, const ModelResource>)
            {
                if (!a_seen.insert(a_resource.get()).second)
                {
                    return 0;
                }
                std::size_t bytes =
                    sizeof(ModelResource) + a_resource->asset.assetId.size() + a_resource->asset.source.utf8().size();
                if (a_resource->asset.materialAssetId)
                {
                    bytes += a_resource->asset.materialAssetId->size();
                }
                for (const auto &mesh : a_resource->asset.meshes)
                {
                    bytes += sizeof(ModelMesh) + mesh.name.size();
                    for (const auto &part : mesh.submeshes)
                    {
                        bytes += sizeof(ModelSubMesh) + part.materialSlotId.size();
                    }
                }
                for (const auto &slot : a_resource->asset.materialSlots)
                {
                    bytes += sizeof(ModelMaterialSlot) + slot.id.size() + slot.name.size();
                    if (slot.materialAssetId)
                    {
                        bytes += slot.materialAssetId->size();
                    }
                }
                if (a_resource->mesh && a_seen.insert(a_resource->mesh.get()).second)
                {
                    const auto &mesh = *a_resource->mesh;
                    bytes += sizeof(MeshData) + mesh.positions().size_bytes() + mesh.normals().size_bytes() +
                             mesh.uv0().size_bytes() + mesh.indices16().size_bytes() + mesh.indices32().size_bytes();
                }
                bytes += material_size(a_resource->material.get()) +
                         a_resource->materials.size() * sizeof(std::shared_ptr<const MaterialResource>);
                for (const auto &material : a_resource->materials)
                {
                    bytes += material_size(material.get());
                }
                return bytes;
            }
            else if constexpr (std::is_same_v<T, const SceneResource>)
            {
                return a_seen.insert(a_resource.get()).second
                           ? sizeof(SceneResource) + a_resource->assetId.size() + a_resource->payload.size()
                           : 0;
            }
            else
            {
                return a_seen.insert(a_resource.get()).second
                           ? sizeof(PrefabResource) + a_resource->assetId.size() + a_resource->bytes.size() +
                                 a_resource->dependencies.size() * sizeof(AssetId)
                           : 0;
            }
        },
        a_value);
}
} // namespace

void RetainedResourceCache::set_budget(std::size_t a_bytes) noexcept
{
    m_maxCachedBytes = a_bytes;
}

void RetainedResourceCache::clear() noexcept
{
    const std::lock_guard lock(m_mutex);
    m_entries.clear();
}

void RetainedResourceCache::retain(const AssetId &a_id, const resourceValue &a_value) noexcept
{
    if (m_maxCachedBytes == 0)
    {
        return;
    }
    try
    {
        const std::lock_guard lock(m_mutex);
        // 一件だけで上限を超す Asset は利用者へ返し、既存の有用な Cache を追い出さない
        std::set<const void *> standalone;
        if (retained_size(a_value, standalone) > m_maxCachedBytes)
        {
            return;
        }
        m_entries.insert_or_assign(a_id, Cached{a_value, ++m_nextRecency});
        for (;;)
        {
            std::set<const void *> seen;
            std::size_t bytes = 0;
            bool isOverBudget = false;
            for (const auto &[id, entry] : m_entries)
            {
                const auto valueBytes = retained_size(entry.value, seen);
                if (valueBytes > m_maxCachedBytes - bytes)
                {
                    isOverBudget = true;
                    break;
                }
                bytes += valueBytes;
            }
            if (!isOverBudget)
            {
                break;
            }
            const auto oldest =
                std::ranges::min_element(m_entries, {}, [](const auto &a_entry) { return a_entry.second.recency; });
            m_entries.erase(oldest);
        }
    }
    catch (const std::bad_alloc &)
    {
        // 計測途中の失敗でも保持量を無制限にしない。利用者の所有参照は維持する
        clear();
    }
}
} // namespace cue::detail
