#include <Assets/ResourceManager.h>

#include <algorithm>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <utility>

#include <Assets/BuiltinMesh.h>
#include <Assets/MaterialProperties.h>

#include "EffectDependencies.h"
#include "ResourceRequests.h"
#include "RetainedResourceCache.h"

namespace cue
{
namespace
{
/// @brief 取消を対象の読み込み失敗と区別して返す
[[nodiscard]] Error cancelled()
{
    return {ErrorCategory::InvalidState, "ResourceManager.cancelled"};
}

/// @brief 組み込み ID の Geometry と Material 参照を、Project 側の Reader から独立して解決する
[[nodiscard]] Result<ModelData> read_builtin_model(const AssetId &a_id)
{
    using modelResult = Result<ModelData>;
    auto mesh = create_builtin_mesh(a_id.text());
    if (!mesh.has_value())
    {
        return modelResult::failure(std::move(*mesh.try_error()));
    }
    return modelResult::success({{a_id.text(), {}, std::nullopt}, mesh.take_value()});
}

/// @brief 同じ型の CPU 資源を、実行中の共有と利用中の再利用に分けて保持する
template <class T>
class ResourceCache final
{
    using resource = std::shared_ptr<const T>;
    using loadResult = Result<resource>;

    struct Pending final
    {
        // 読み込み中に例外が発生しても、全待機者へ配れる失敗値を先に用意する
        loadResult result = loadResult::failure({ErrorCategory::PlatformFailure, "ResourceManager.loader_exception"});
        std::condition_variable_any completed;
        bool isComplete = false;
    };

    struct Entry final
    {
        std::weak_ptr<const T> resource;
        std::shared_ptr<Pending> pending;
    };

  public:
    /// @brief 同じ ID には一度だけ Reader を実行し、他の取得者は同一結果を待つ
    template <class Reader>
    [[nodiscard]] loadResult load(const AssetId &a_id, std::stop_token a_stop, Reader &&a_read)
    {
        try
        {
            if (a_stop.stop_requested())
            {
                return loadResult::failure(cancelled());
            }

            std::shared_ptr<Pending> pending;
            {
                std::unique_lock lock(m_mutex);
                auto &entry = m_entries[a_id.text()];
                if (auto ready = entry.resource.lock())
                {
                    return loadResult::success(std::move(ready));
                }
                if (entry.pending)
                {
                    // 取り消す利用者自身の待機だけを解除し、共有読込の結果は他の利用者へ届ける
                    pending = entry.pending;
                    if (!pending->completed.wait(lock, a_stop, [&] { return pending->isComplete; }))
                    {
                        return loadResult::failure(cancelled());
                    }
                    return get_result(*pending, a_stop);
                }
                pending = std::make_shared<Pending>();
                entry.pending = pending;
            }

            // I/O や下位依存の取得中に、この型の他の利用者を止めない
            try
            {
                pending->result = a_read();
            }
            catch (...)
            {
                // 先に確保した失敗値を公開し、待機者を残さない
            }
            {
                const std::lock_guard lock(m_mutex);
                const auto entry = m_entries.find(a_id.text());
                if (const auto *loaded = pending->result.try_value())
                {
                    entry->second.resource = *loaded;
                    entry->second.pending.reset();
                }
                else
                {
                    // 一時的な失敗を恒久的に記憶せず、その時点の待機者だけに伝える
                    m_entries.erase(entry);
                }
                pending->isComplete = true;
            }
            pending->completed.notify_all();
            return get_result(*pending, a_stop);
        }
        catch (const std::bad_alloc &)
        {
            return loadResult::failure({ErrorCategory::PlatformFailure, "ResourceManager.cache_allocation"});
        }
    }

  private:
    /// @brief 完了済みの所有参照または診断を各利用者へ渡す
    [[nodiscard]] static loadResult get_result(const Pending &a_pending, std::stop_token a_stop)
    {
        if (a_stop.stop_requested())
        {
            return loadResult::failure(cancelled());
        }
        if (const auto *loaded = a_pending.result.try_value())
        {
            return loadResult::success(*loaded);
        }
        return loadResult::failure(*a_pending.result.try_error());
    }

    std::mutex m_mutex;
    std::map<std::string, Entry, std::less<>> m_entries;
};
} // namespace

struct ResourceManager::State final
{
    /// @brief 検証済み Reader を保管し、型ごとのキャッシュを空にする
    State(AsyncResourceLoaders a_loaders, bool a_isStartup)
        : loaders(std::move(a_loaders)), isStartup(a_isStartup)
    {
    }

    AsyncResourceLoaders loaders;
    const bool isStartup;
    ResourceCache<TextureResource> textures;
    ResourceCache<MaterialResource> materials;
    ResourceCache<ModelResource> models;
    ResourceCache<SceneResource> scenes;
    ResourceCache<PrefabResource> prefabs;
    // Script の実行中は保持予算に関係なく同じ世代の Table を返す
    std::map<std::string, DataTable, std::less<>> tables;
    bool hasPreloadedTables = false;
    detail::RetainedResourceCache retained;
};

void ResourceManager::set_cache_budget(std::size_t a_bytes) noexcept
{
    m_state->retained.set_budget(a_bytes);
}

void ResourceManager::retain_async(const AssetId &a_id, const resourceValue &a_value) noexcept
{
    m_state->retained.retain(a_id, a_value);
}

void ResourceManager::clear_cached() noexcept
{
    m_state->retained.clear();
}

Result<void> ResourceManager::preload_tables(std::stop_token a_stop)
{
    if (a_stop.stop_requested())
    {
        return Result<void>::failure(cancelled());
    }
    if (m_state->hasPreloadedTables || !m_state->loaders.readTables)
    {
        return Result<void>::success();
    }
    try
    {
        auto loaded = m_state->loaders.readTables(a_stop);
        if (!loaded.has_value())
        {
            return Result<void>::failure(std::move(*loaded.try_error()));
        }
        decltype(m_state->tables) candidate;
        for (auto &[id, table] : *loaded.try_value())
        {
            if (!is_valid_asset_id(id) || !candidate.try_emplace(std::move(id), std::move(table)).second)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "ResourceManager.table_id"});
            }
        }
        if (a_stop.stop_requested())
        {
            return Result<void>::failure(cancelled());
        }
        m_state->tables.swap(candidate);
        m_state->hasPreloadedTables = true;
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "ResourceManager.table_allocation"});
    }
}

const DataTable *ResourceManager::find_table(std::string_view a_assetId) const noexcept
{
    const auto found = m_state->tables.find(a_assetId);
    return found == m_state->tables.end() ? nullptr : &found->second;
}

const AssetCatalog *ResourceManager::source_catalog() const noexcept
{
    return m_state->loaders.catalog.get();
}

Result<std::unique_ptr<ResourceManager>> ResourceManager::create(ResourceLoaders a_loaders)
{
    using managerResult = Result<std::unique_ptr<ResourceManager>>;
    if (!a_loaders.readTexture || !a_loaders.readMaterial || !a_loaders.readModel)
    {
        return managerResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.loaders"});
    }
    try
    {
        return create_source({
            .readTexture = [read = std::move(a_loaders.readTexture)](const AssetId &a_id, std::stop_token)
            { return read(a_id); },
            .readMaterial = [read = std::move(a_loaders.readMaterial)](const AssetId &a_id, std::stop_token)
            { return read(a_id); },
            .readModel = [read = std::move(a_loaders.readModel)](const AssetId &a_id, std::stop_token)
            { return read(a_id); },
            .readAudio = std::move(a_loaders.readAudio),
            .readEffect = std::move(a_loaders.readEffect),
        });
    }
    catch (const std::bad_alloc &)
    {
        return managerResult::failure({ErrorCategory::PlatformFailure, "ResourceManager.create_allocation"});
    }
}

Result<std::unique_ptr<ResourceManager>> ResourceManager::create_builtin()
{
    return create_source({});
}

Result<AudioClip> ResourceManager::read_audio(std::string_view a_assetId, std::stop_token a_stop) const
{
    if (a_stop.stop_requested() || !m_state->loaders.readAudio)
    {
        return Result<AudioClip>::failure(
            {ErrorCategory::InvalidState, a_stop.stop_requested() ? "AudioClip.cancelled" : "ResourceManager.no_audio"});
    }
    auto id = AssetId::parse(a_assetId, AssetKind::Audio);
    if (!id.has_value())
    {
        return Result<AudioClip>::failure(*id.try_error());
    }
    return m_state->loaders.readAudio(*id.try_value(), a_stop);
}

Result<EffectResource> ResourceManager::read_effect(std::string_view a_assetId, std::stop_token a_stop)
{
    return read_effect_impl(a_assetId, a_stop, false);
}

Result<EffectResource> ResourceManager::read_effect_impl(std::string_view a_assetId, std::stop_token a_stop,
                                                         bool a_isWorker)
{
    using effectResult = Result<EffectResource>;
    try
    {
        if (a_stop.stop_requested())
        {
            return effectResult::failure(cancelled());
        }
        if (!m_state->loaders.readEffect)
        {
            return effectResult::failure({ErrorCategory::InvalidState, "ResourceManager.no_effect"});
        }
        // 親と子の両方で参照先 ID と読み込んだ定義を照合してから依存関係を辿る
        const auto readDefinition = [&](std::string_view a_key) -> Result<EffectAsset>
        {
            const auto id = AssetId::parse(a_key, AssetKind::Effect);
            if (!id.has_value())
            {
                return Result<EffectAsset>::failure(*id.try_error());
            }
            auto asset = m_state->loaders.readEffect(*id.try_value(), a_stop);
            if (!asset.has_value())
            {
                return Result<EffectAsset>::failure(*asset.try_error());
            }
            if (asset.try_value()->assetId != a_key)
            {
                return Result<EffectAsset>::failure({ErrorCategory::InvalidState, "ResourceManager.effect_id"});
            }
            const auto valid = validate_effect_asset(*asset.try_value());
            if (!valid.has_value())
            {
                return Result<EffectAsset>::failure(*valid.try_error());
            }
            return asset;
        };
        auto asset = readDefinition(a_assetId);
        if (!asset.has_value())
        {
            return effectResult::failure(*asset.try_error());
        }
        // 同一 Worker 内で子定義を解決し、走査中の参照が挿入で無効にならないようにする
        std::map<std::string, EffectAsset, std::less<>> definitions;
        const auto resolve = [&](const std::string &a_key) -> Result<const EffectAsset *>
        {
            using childResult = Result<const EffectAsset *>;
            if (a_stop.stop_requested())
            {
                return childResult::failure(cancelled());
            }
            if (const auto found = definitions.find(a_key); found != definitions.end())
            {
                return childResult::success(&found->second);
            }
            auto child = readDefinition(a_key);
            if (!child.has_value())
            {
                return childResult::failure(*child.try_error());
            }
            const auto inserted = definitions.emplace(a_key, child.take_value());
            return childResult::success(&inserted.first->second);
        };
        auto tree = detail::validate_effect_tree(*asset.try_value(), resolve);
        if (!tree.has_value())
        {
            return effectResult::failure(*tree.try_error());
        }
        // 子 Effect も含めて ID ごとに一度だけ解決する。Model の既定 Material は ModelResource が保持する
        EffectResource result;
        const auto load = [&]<class T>(AssetKind a_kind, std::vector<std::shared_ptr<const T>> &a_output,
                                       auto a_read) -> Result<void>
        {
            auto ids = effect_reference_asset_ids(*asset.try_value(), a_kind);
            for (const auto &entry : definitions)
            {
                const auto childIds = effect_reference_asset_ids(entry.second, a_kind);
                ids.insert(ids.end(), childIds.begin(), childIds.end());
            }
            std::ranges::sort(ids);
            ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
            a_output.reserve(ids.size());
            for (const auto id : ids)
            {
                const auto dependency = AssetId::parse(id, a_kind);
                if (!dependency.has_value())
                {
                    return Result<void>::failure(*dependency.try_error());
                }
                const auto &key = *dependency.try_value();
                if (a_isWorker)
                {
                    // 単一 Worker でも自身が生成した依存要求を待ち続けない
                    auto loaded = load_dependency(key, a_stop);
                    if (!loaded.has_value())
                    {
                        return Result<void>::failure(*loaded.try_error());
                    }
                    auto *value = std::get_if<std::shared_ptr<const T>>(loaded.try_value());
                    if (!value || !*value)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidState, "ResourceManager.effect_dependency"});
                    }
                    a_output.push_back(std::move(*value));
                    continue;
                }
                auto loaded = (this->*a_read)(key, a_stop);
                if (!loaded.has_value())
                {
                    return Result<void>::failure(*loaded.try_error());
                }
                a_output.push_back(loaded.take_value());
            }
            return Result<void>::success();
        };
        auto textures = load(AssetKind::Texture, result.textures, &ResourceManager::load_texture);
        if (!textures.has_value())
        {
            return effectResult::failure(*textures.try_error());
        }
        auto models = load(AssetKind::Model, result.models, &ResourceManager::load_model);
        if (!models.has_value())
        {
            return effectResult::failure(*models.try_error());
        }
        auto materials = load(AssetKind::Material, result.materials, &ResourceManager::load_material);
        if (!materials.has_value())
        {
            return effectResult::failure(*materials.try_error());
        }
        if (a_stop.stop_requested())
        {
            return effectResult::failure(cancelled());
        }
        // 借用中の ID を使い終えてから定義を移動する
        result.asset = asset.take_value();
        result.childEffects.reserve(definitions.size());
        for (auto &entry : definitions)
        {
            result.childEffects.push_back({std::move(entry.second)});
        }
        return effectResult::success(std::move(result));
    }
    catch (const std::bad_alloc &)
    {
        return effectResult::failure({ErrorCategory::PlatformFailure, "ResourceManager.effect_allocation"});
    }
}

Result<std::unique_ptr<ResourceManager>> ResourceManager::create_for_startup(AsyncResourceLoaders a_loaders)
{
    if (!a_loaders.readTexture || !a_loaders.readMaterial || !a_loaders.readModel)
    {
        return Result<std::unique_ptr<ResourceManager>>::failure(
            {ErrorCategory::InvalidArgument, "ResourceManager.loaders"});
    }
    return create_source(std::move(a_loaders), true);
}

/// @brief 単独の作成 API でも、起動済み Worker まで揃った Manager だけを公開する
static Result<std::unique_ptr<ResourceManager>> activate_async(Result<std::unique_ptr<ResourceManager>> a_manager,
                                                               ThreadFactory &a_factory, ResourceStreamingConfig a_config)
{
    if (!a_manager.has_value())
    {
        return a_manager;
    }
    auto started = (*a_manager.try_value())->start_async(a_factory, a_config);
    if (!started.has_value())
    {
        return Result<std::unique_ptr<ResourceManager>>::failure(std::move(*started.try_error()));
    }
    return a_manager;
}

Result<std::unique_ptr<ResourceManager>> ResourceManager::create_async(AsyncResourceLoaders a_loaders,
                                                                        ThreadFactory &a_factory,
                                                                        ResourceStreamingConfig a_config)
{
    return activate_async(create_for_startup(std::move(a_loaders)), a_factory, a_config);
}

Result<std::unique_ptr<ResourceManager>> ResourceManager::create_async_builtin(ThreadFactory &a_factory,
                                                                               ResourceStreamingConfig a_config)
{
    return activate_async(create_builtin(), a_factory, a_config);
}

Result<std::unique_ptr<ResourceManager>> ResourceManager::create_source(AsyncResourceLoaders a_loaders,
                                                                         bool a_isStartup)
{
    using managerResult = Result<std::unique_ptr<ResourceManager>>;
    try
    {
        auto state = std::make_unique<State>(std::move(a_loaders), a_isStartup);
        return managerResult::success(std::make_unique<ResourceManager>(CreateToken{}, std::move(state)));
    }
    catch (const std::bad_alloc &)
    {
        return managerResult::failure({ErrorCategory::PlatformFailure, "ResourceManager.create_allocation"});
    }
}

ResourceManager::ResourceManager(CreateToken, std::unique_ptr<State> a_state) noexcept : m_state(std::move(a_state))
{
}

ResourceManager::~ResourceManager()
{
    // 明示停止がなくても、下位の Reader や Source の解放より先に Worker を回収する
    try
    {
        static_cast<void>(shutdown());
    }
    catch (...)
    {
        // Thread の自動回収を維持し、破棄中の診断確保の例外を伝播させない
    }
}

/// @brief 共有要求の結果を既存の型付き API へ渡す
template <class T>
static Result<std::shared_ptr<const T>> typed_request_value(const AssetId &a_id, Result<resourceValue> a_result)
{
    using typedResult = Result<std::shared_ptr<const T>>;
    if (!a_result.has_value())
    {
        return typedResult::failure(std::move(*a_result.try_error()));
    }
    if (auto *value = std::get_if<std::shared_ptr<const T>>(a_result.try_value()))
    {
        return typedResult::success(std::move(*value));
    }
    return typedResult::failure({ErrorCategory::InvalidState, "ResourceManager.request_type:" + a_id.text()});
}

template <class T>
Result<std::shared_ptr<const T>> ResourceManager::wait_for(const AssetId &a_id, std::stop_token a_stop)
{
    using typedResult = Result<std::shared_ptr<const T>>;
    if (a_stop.stop_requested())
    {
        return typedResult::failure(cancelled());
    }
    auto requested = request(a_id);
    if (!requested.has_value())
    {
        return typedResult::failure(std::move(*requested.try_error()));
    }
    return typed_request_value<T>(a_id, requested.try_value()->wait(a_stop));
}

/// @brief 型付き Reader の所有値を非同期結果へ移し、下位の診断を保つ
template <class T>
static Result<resourceValue> make_request_value(Result<std::shared_ptr<const T>> a_result)
{
    return a_result.has_value() ? Result<resourceValue>::success(a_result.take_value())
                                : Result<resourceValue>::failure(std::move(*a_result.try_error()));
}

Result<resourceValue> ResourceManager::load_asset(const AssetId &a_id, std::stop_token a_stop)
{
    switch (a_id.kind())
    {
    case AssetKind::Texture:
        return make_request_value(load_texture_impl(a_id, a_stop));
    case AssetKind::Material:
        return make_request_value(load_material_impl(a_id, a_stop));
    case AssetKind::Model:
        return make_request_value(load_model_impl(a_id, a_stop));
    case AssetKind::Scene:
        return make_request_value(load_scene_impl(a_id, a_stop));
    case AssetKind::Prefab:
        return make_request_value(load_prefab_impl(a_id, a_stop));
    case AssetKind::Effect:
    {
        auto effect = read_effect_impl(a_id.text(), a_stop, true);
        if (!effect.has_value())
        {
            return Result<resourceValue>::failure(*effect.try_error());
        }
        return Result<resourceValue>::success(std::make_shared<const EffectResource>(effect.take_value()));
    }
    default:
        return Result<resourceValue>::failure({ErrorCategory::InvalidArgument, "ResourceManager.kind:" + a_id.text()});
    }
}

Result<std::shared_ptr<const TextureResource>> ResourceManager::load_texture(const AssetId &a_id,
                                                                            std::stop_token a_stop)
{
    if (m_async && a_id.kind() == AssetKind::Texture)
    {
        return wait_for<TextureResource>(a_id, a_stop);
    }
    return load_texture_impl(a_id, a_stop);
}

Result<std::shared_ptr<const TextureResource>> ResourceManager::load_texture_impl(const AssetId &a_id,
                                                                                  std::stop_token a_stop)
{
    using textureResult = Result<std::shared_ptr<const TextureResource>>;
    if (a_id.kind() != AssetKind::Texture)
    {
        return textureResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.kind:" + a_id.text()});
    }
    if (!m_state->loaders.readTexture)
    {
        return textureResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.missing_reader:" + a_id.text()});
    }
    return m_state->textures.load(a_id, a_stop, [&]
    {
        auto loaded = m_state->loaders.readTexture(a_id, a_stop);
        if (loaded.has_value() && (!*loaded.try_value() || (*loaded.try_value())->assetId != a_id.text()))
        {
            return textureResult::failure({ErrorCategory::InvalidState, "ResourceManager.texture_id:" + a_id.text()});
        }
        return loaded;
    });
}

Result<std::shared_ptr<const MaterialResource>> ResourceManager::load_material(const AssetId &a_id,
                                                                               std::stop_token a_stop)
{
    if (m_async && a_id.kind() == AssetKind::Material)
    {
        return wait_for<MaterialResource>(a_id, a_stop);
    }
    return load_material_impl(a_id, a_stop);
}

Result<std::shared_ptr<const MaterialResource>> ResourceManager::load_material_impl(const AssetId &a_id,
                                                                                    std::stop_token a_stop)
{
    using materialResult = Result<std::shared_ptr<const MaterialResource>>;
    if (a_id.kind() != AssetKind::Material)
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.kind:" + a_id.text()});
    }
    if (!m_state->loaders.readMaterial)
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.missing_reader:" + a_id.text()});
    }
    return m_state->materials.load(a_id, a_stop, [&]
    {
        auto loaded = m_state->loaders.readMaterial(a_id, a_stop);
        if (!loaded.has_value())
        {
            return materialResult::failure(std::move(*loaded.try_error()));
        }
        auto material = loaded.take_value();
        if (material.assetId != a_id.text())
        {
            return materialResult::failure({ErrorCategory::InvalidState, "ResourceManager.material_id:" + a_id.text()});
        }

        if (!is_valid_material_alpha(material.alpha) ||
            (material.alphaOverride && !is_valid_material_alpha(*material.alphaOverride)))
        {
            return materialResult::failure({ErrorCategory::InvalidArgument,
                                            "ResourceManager.material_alpha:" + a_id.text()});
        }
        if (material.metallicRoughnessTexture &&
            (!material.metallicRoughness || material.baseColorTexture == material.metallicRoughnessTexture))
        {
            return materialResult::failure({ErrorCategory::InvalidArgument,
                                            "ResourceManager.metallic_roughness_texture:" + a_id.text()});
        }
        if (!is_valid_surface_layers(material.surface.layers))
        {
            return materialResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.material_surface:" + a_id.text()});
        }
        const auto loadTexture = [&](const std::optional<std::string> &a_reference)
            -> Result<std::shared_ptr<const TextureResource>>
        {
            using textureResult = Result<std::shared_ptr<const TextureResource>>;
            if (!a_reference)
            {
                return textureResult::success(nullptr);
            }
            auto id = AssetId::parse(*a_reference, AssetKind::Texture);
            if (!id.has_value())
            {
                return textureResult::failure(std::move(*id.try_error()));
            }
            // 起動用の単独 Loader では、Scene の取消を依存先の I/O まで届ける
            const auto syncStop = m_state->isStartup ? a_stop : std::stop_token{};
            return m_async ? typed_request_value<TextureResource>(*id.try_value(), load_dependency(*id.try_value(), a_stop))
                           : load_texture_impl(*id.try_value(), syncStop);
        };
        auto texture = loadTexture(material.baseColorTexture);
        if (!texture.has_value())
        {
            return materialResult::failure(std::move(*texture.try_error()));
        }
        auto map = loadTexture(material.metallicRoughnessTexture);
        if (!map.has_value())
        {
            return materialResult::failure(std::move(*map.try_error()));
        }
        if (*map.try_value() && (*map.try_value())->data.colorSpace != TextureColorSpace::Linear)
        {
            return materialResult::failure({ErrorCategory::InvalidArgument,
                "ResourceManager.metallicRoughnessTexture.requires_linear:" + a_id.text()});
        }
        // 同じ画像の別チャンネルを利用する場合も ID ごとの依存読込を共有する
        auto resource = std::make_shared<MaterialResource>();
        resource->texture = texture.take_value();
        resource->metallicRoughnessTexture = map.take_value();
        struct SurfaceMap final
        {
            const std::optional<std::string> &id;
            std::shared_ptr<const TextureResource> &target;
            TextureColorSpace space;
            const char *name;
        };
        const auto &surface = material.surface;
        const SurfaceMap maps[] = {
            {surface.normalTexture, resource->normalTexture, TextureColorSpace::Linear, "normalTexture"},
            {surface.emissiveTexture, resource->emissiveTexture, TextureColorSpace::Srgb, "emissiveTexture"},
            {surface.occlusionTexture, resource->occlusionTexture, TextureColorSpace::Linear, "occlusionTexture"},
            {surface.anisotropyTexture, resource->anisotropyTexture, TextureColorSpace::Linear, "anisotropyTexture"},
            {surface.coatNormalTexture, resource->coatNormalTexture, TextureColorSpace::Linear, "coatNormalTexture"}};
        for (const auto &layer : maps)
        {
            if (!layer.id)
            {
                continue;
            }
            auto loadedMap = loadTexture(layer.id);
            if (!loadedMap.has_value())
            {
                return materialResult::failure(std::move(*loadedMap.try_error()));
            }
            layer.target = loadedMap.take_value();
            if (layer.target->data.isCube || layer.target->data.colorSpace != layer.space)
            {
                const auto reason = layer.target->data.isCube ? ".requires_2d:"
                    : layer.space == TextureColorSpace::Linear ? ".requires_linear:" : ".requires_srgb:";
                return materialResult::failure({ErrorCategory::InvalidArgument,
                    std::string("ResourceManager.") + layer.name + reason + a_id.text()});
            }
        }
        // グラフの展開と接続検証を読み込み要求の完了前に行い、描画スレッドには確定値を渡す
        if (!material.surface.graph.nodes.empty())
        {
            auto program = compile_material_graph(material.surface.graph);
            if (!program.has_value())
            {
                return materialResult::failure(*program.try_error());
            }
            resource->program = std::make_shared<const MaterialProgram>(program.take_value());
        }
        resource->material = std::move(material);
        return materialResult::success(std::move(resource));
    });
}

Result<std::shared_ptr<const ModelResource>> ResourceManager::load_model(const AssetId &a_id, std::stop_token a_stop)
{
    if (m_async && a_id.kind() == AssetKind::Model)
    {
        return wait_for<ModelResource>(a_id, a_stop);
    }
    return load_model_impl(a_id, a_stop);
}

Result<std::shared_ptr<const ModelResource>> ResourceManager::load_model_impl(const AssetId &a_id,
                                                                              std::stop_token a_stop)
{
    using modelResult = Result<std::shared_ptr<const ModelResource>>;
    if (a_id.kind() != AssetKind::Model)
    {
        return modelResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.kind:" + a_id.text()});
    }
    if (!a_id.is_builtin() && !m_state->loaders.readModel)
    {
        return modelResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.missing_reader:" + a_id.text()});
    }
    return m_state->models.load(a_id, a_stop, [&]
    {
        // 組み込み ID は Project の内容に左右されず、他の Model と同じ寿命契約で共有する
        auto loaded = a_id.is_builtin() ? read_builtin_model(a_id) : m_state->loaders.readModel(a_id, a_stop);
        if (!loaded.has_value())
        {
            return modelResult::failure(std::move(*loaded.try_error()));
        }
        auto model = loaded.take_value();
        if (model.asset.assetId != a_id.text())
        {
            return modelResult::failure({ErrorCategory::InvalidState, "ResourceManager.model_id:" + a_id.text()});
        }

        const auto loadMaterial = [this, a_stop](std::string_view a_assetId)
        {
            using materialResult = Result<std::shared_ptr<const MaterialResource>>;
            auto id = AssetId::parse(a_assetId, AssetKind::Material);
            if (!id.has_value())
            {
                return materialResult::failure(std::move(*id.try_error()));
            }
            const auto syncStop = m_state->isStartup ? a_stop : std::stop_token{};
            return m_async ? typed_request_value<MaterialResource>(*id.try_value(), load_dependency(*id.try_value(), a_stop))
                           : load_material_impl(*id.try_value(), syncStop);
        };

        std::shared_ptr<const MaterialResource> material;
        if (model.asset.materialAssetId)
        {
            auto dependency = loadMaterial(*model.asset.materialAssetId);
            if (!dependency.has_value())
            {
                return modelResult::failure(std::move(*dependency.try_error()));
            }
            material = dependency.take_value();
        }
        std::vector<std::shared_ptr<const MaterialResource>> materials;
        materials.reserve(model.asset.materialSlots.size());
        for (const auto &slot : model.asset.materialSlots)
        {
            if (!slot.materialAssetId)
            {
                materials.emplace_back();
                continue;
            }
            // 同じ Material を使う Slot は通常の依存解決を通り、CPU 資源の所有を共有する
            auto dependency = loadMaterial(*slot.materialAssetId);
            if (!dependency.has_value())
            {
                return modelResult::failure(std::move(*dependency.try_error()));
            }
            materials.push_back(dependency.take_value());
        }
        auto mesh = std::make_shared<const MeshData>(std::move(model.mesh));
        return modelResult::success(std::make_shared<const ModelResource>(
            ModelResource{std::move(model.asset), std::move(mesh), std::move(material), std::move(materials)}));
    });
}

Result<std::shared_ptr<const SceneResource>> ResourceManager::load_scene(const AssetId &a_id, std::stop_token a_stop)
{
    if (m_async && a_id.kind() == AssetKind::Scene)
    {
        return wait_for<SceneResource>(a_id, a_stop);
    }
    return load_scene_impl(a_id, a_stop);
}

Result<std::shared_ptr<const SceneResource>> ResourceManager::load_scene_impl(const AssetId &a_id,
                                                                              std::stop_token a_stop)
{
    using sceneResult = Result<std::shared_ptr<const SceneResource>>;
    if (a_id.kind() != AssetKind::Scene)
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.kind:" + a_id.text()});
    }
    if (!m_state->loaders.readScene)
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.missing_reader:" + a_id.text()});
    }
    return m_state->scenes.load(a_id, a_stop, [&]
    {
        auto loaded = m_state->loaders.readScene(a_id, a_stop);
        if (!loaded.has_value())
        {
            return sceneResult::failure(std::move(*loaded.try_error()));
        }
        return sceneResult::success(
            std::make_shared<const SceneResource>(SceneResource{a_id.text(), loaded.take_value()}));
    });
}

Result<std::shared_ptr<const PrefabResource>> ResourceManager::load_prefab(const AssetId &a_id, std::stop_token a_stop)
{
    if (m_async && a_id.kind() == AssetKind::Prefab)
    {
        return wait_for<PrefabResource>(a_id, a_stop);
    }
    return load_prefab_impl(a_id, a_stop);
}

Result<std::shared_ptr<const PrefabResource>> ResourceManager::load_prefab_impl(const AssetId &a_id,
                                                                                std::stop_token a_stop)
{
    using prefabResult = Result<std::shared_ptr<const PrefabResource>>;
    if (a_id.kind() != AssetKind::Prefab)
    {
        return prefabResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.kind:" + a_id.text()});
    }
    if (!m_state->loaders.readPrefab)
    {
        return prefabResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.missing_reader:" + a_id.text()});
    }
    return m_state->prefabs.load(a_id, a_stop, [&]
    {
        auto loaded = m_state->loaders.readPrefab(a_id, a_stop);
        if (!loaded.has_value())
        {
            return prefabResult::failure(std::move(*loaded.try_error()));
        }
        if (loaded.try_value()->assetId != a_id.text())
        {
            return prefabResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.prefab_id:" + a_id.text()});
        }
        return prefabResult::success(std::make_shared<const PrefabResource>(loaded.take_value()));
    });
}
} // namespace cue
