#include "SceneStreaming.h"

#include <algorithm>
#include <limits>
#include <map>
#include <new>
#include <string_view>
#include <utility>

#include <Runtime/World.h>
#include <SceneRuntime/PrefabInstantiation.h>
#include <SceneRuntime/SceneInstantiation.h>

namespace cue
{
namespace
{
constexpr std::size_t k_maxRequests = 256;

/// @brief 旧世代を転送中の描画側へ、新しい公開を次の更新で再試行する
bool is_renderer_busy(const Error &a_error)
{
    return a_error.category == ErrorCategory::InvalidState && a_error.operation == "SceneStreaming.render_busy";
}

/// @brief Pack 索引を使わない Play の本文を解析し、要求 ID と本文の一致を確認する
Result<Scene> parse_scene_resource(const SceneResource &a_resource)
{
    const auto bytes = a_resource.bytes();
    if (bytes.empty())
    {
        return Result<Scene>::failure({ErrorCategory::InvalidArgument, "SceneStreaming.empty_scene"});
    }
    auto parsed = Scene::parse({reinterpret_cast<const char *>(bytes.data()), bytes.size()});
    if (parsed.has_value() && parsed.try_value()->descriptor().sceneId != a_resource.assetId)
    {
        return Result<Scene>::failure({ErrorCategory::InvalidArgument, "SceneStreaming.scene_id"});
    }
    return parsed;
}
} // namespace

SceneStreaming::SceneStreaming(ResourceManager &a_assets, SceneInstanceHandle a_startup, SceneLoadingConfig a_config)
    : m_assets(a_assets), m_config(std::move(a_config)), m_startup(a_startup),
      m_startupAssets{std::move(m_config.startupModels), std::move(m_config.startupMaterials)}
{
    // 初期世代は Host が公開済み。最初の要求でも不要な再転送を発生させない
    m_published = m_startupAssets;
}

SceneStreaming::~SceneStreaming()
{
    cancel_prepared_assets();
    for (auto &entry : m_requests)
    {
        if (entry.second.parse)
        {
            entry.second.parse->stop.request_stop();
        }
    }
}

const SceneStreaming::Request *SceneStreaming::active_request() const noexcept
{
    if (m_startup)
    {
        return nullptr;
    }
    for (const auto &[ticket, request] : m_requests)
    {
        if (request.instance && !request.isPrefab)
        {
            return &request;
        }
    }
    return nullptr;
}

std::optional<RenderAmbientLight> SceneStreaming::fallback_ambient() const noexcept
{
    const auto *active = active_request();
    return active ? active->ambient : std::nullopt;
}

const SceneSkyboxView *SceneStreaming::active_skybox() const noexcept
{
    const auto *active = active_request();
    return active ? &active->skybox : nullptr;
}

std::vector<LoadedSceneView> SceneStreaming::loaded_scenes() const
{
    std::vector<LoadedSceneView> result;
    for (const auto &[ticket, request] : m_requests)
    {
        if (request.instance && request.inspectedScene)
        {
            result.push_back({ticket, request.inspectedScene});
        }
    }
    return result;
}

std::uint64_t SceneStreaming::inspect_ticket(SceneInstanceHandle a_instance) const noexcept
{
    for (const auto &[ticket, request] : m_requests)
    {
        if (request.instance == a_instance && request.inspectedScene && !request.willUnload)
        {
            return ticket;
        }
    }
    return 0;
}

std::optional<SceneInstanceHandle> SceneStreaming::inspect_instance(std::uint64_t a_ticket) const noexcept
{
    const auto found = m_requests.find(a_ticket);
    if (found != m_requests.end() && found->second.inspectedScene && !found->second.willUnload)
    {
        return found->second.instance;
    }
    return {};
}

std::shared_ptr<const std::string> SceneStreaming::navigation_bake(SceneInstanceHandle a_instance) const noexcept
{
    for (const auto &[ticket, request] : m_requests)
    {
        if (request.instance == a_instance && !request.willUnload)
        {
            return request.navigationBake;
        }
    }
    return {};
}

std::shared_ptr<const ModelResource> SceneStreaming::model(std::string_view a_id) const noexcept
{
    for (const auto &model : m_published.models)
    {
        if (model && model->asset.assetId == a_id && model->mesh)
        {
            return model;
        }
    }
    return {};
}

std::shared_ptr<const SkinnedMeshData> SceneStreaming::skin(std::string_view a_id) const noexcept
{
    const auto resource = model(a_id);
    return resource ? resource->mesh->skin() : nullptr;
}

std::optional<float> SceneStreaming::clip_duration(std::string_view a_id, std::uint16_t a_clip) const noexcept
{
    const auto skeleton = skin(a_id);
    if (skeleton && a_clip < skeleton->clips.size())
    {
        return skeleton->clips[a_clip].durationSeconds;
    }
    return std::nullopt;
}

const EffectResource *SceneStreaming::effect(std::string_view a_id) const noexcept
{
    const auto find = [&](const auto &a_effects) -> const EffectResource *
    {
        for (const auto &effect : a_effects)
        {
            if (!effect)
            {
                continue;
            }
            if (effect->asset.assetId == a_id)
            {
                return effect.get();
            }
            // Root が保持する子孫からも探し、再生中の参照解決で追加の I/O を行わない
            for (const auto &child : effect->childEffects)
            {
                if (child.asset.assetId == a_id)
                {
                    return &child;
                }
            }
        }
        return nullptr;
    };
    for (const auto &change : m_effectChanges)
    {
        if (const auto *active = find(std::span(&change.active, 1)))
        {
            return active;
        }
    }
    if (const auto *effect = find(m_config.startupEffects))
    {
        return effect;
    }
    for (const auto &[ticket, request] : m_requests)
    {
        if (request.instance || request.pool)
        {
            if (const auto *effect = find(request.effects))
            {
                return effect;
            }
        }
    }
    return nullptr;
}

std::shared_ptr<const TextureResource> SceneStreaming::sprite(std::string_view a_id) const noexcept
{
    for (const auto &change : m_effectChanges)
    {
        if (change.active)
        {
            for (const auto &texture : change.active->textures)
            {
                if (texture->assetId == a_id)
                {
                    return texture;
                }
            }
        }
    }
    for (const auto &[ticket, request] : m_requests)
    {
        if (request.instance || request.pool)
        {
            for (const auto &texture : request.sprites)
            {
                if (texture->assetId == a_id)
                {
                    return texture;
                }
            }
        }
    }
    return {};
}

Result<std::span<const EffectEmitterDesc>> SceneStreaming::effect_nodes(std::string_view a_assetId)
{
    using effectResult = Result<std::span<const EffectEmitterDesc>>;
    if (const auto *resource = effect(a_assetId))
    {
        return effectResult::success(resource->asset.emitters);
    }
    if (const auto found = m_effectTemplates.find(a_assetId); found != m_effectTemplates.end())
    {
        return effectResult::success(found->second);
    }
    auto resource = m_assets.read_effect(a_assetId);
    if (!resource.has_value())
    {
        return effectResult::failure(*resource.try_error());
    }
    try
    {
        // read_effect が検証した同一世代の子孫を使い、再生中の個別再読込を防ぐ
        for (auto &child : resource.try_value()->childEffects)
        {
            m_effectTemplates.try_emplace(child.asset.assetId, std::move(child.asset.emitters));
        }
        const auto stored = m_effectTemplates.try_emplace(std::string(a_assetId),
                                                          std::move(resource.try_value()->asset.emitters));
        return effectResult::success(stored.first->second);
    }
    catch (const std::bad_alloc &)
    {
        return effectResult::failure({ErrorCategory::PlatformFailure, "GameSession.effect_cache.allocation"});
    }
}

ScriptSceneServices SceneStreaming::services()
{
    ScriptSceneServices result;
    // 製品は公開済みの Cook 結果を参照する。Play の起動 Scene は Editor に描画資源があるため
    // 同じ Catalog の定義から初回だけ定数の対応表を作り、テクスチャやモデル本体を要求しない
    result.modelDefinition = [this](std::string_view a_id) -> const ModelAsset *
    {
        for (const auto &model : m_published.models)
        {
            if (model->asset.assetId == a_id)
            {
                return &model->asset;
            }
        }
        if (const auto *catalog = m_assets.source_catalog())
        {
            auto model = catalog->model(a_id);
            return model.has_value() ? *model.try_value() : nullptr;
        }
        return nullptr;
    };
    result.materialProgram = [this](std::string_view a_id) -> const MaterialProgram *
    {
        for (const auto &material : m_published.materials)
        {
            if (material->material.assetId == a_id)
            {
                return material->program.get();
            }
        }
        if (const auto *catalog = m_assets.source_catalog())
        {
            const auto cached = m_projectPrograms.find(a_id);
            if (cached != m_projectPrograms.end())
            {
                return &cached->second;
            }
            auto material = catalog->material(a_id);
            if (material.has_value())
            {
                auto program = compile_material_graph((*material.try_value())->surface.graph);
                if (program.has_value())
                {
                    return &m_projectPrograms.emplace(a_id, program.take_value()).first->second;
                }
            }
        }
        return nullptr;
    };
    result.request = [this](auto a_owner, auto a_id) { return request(a_owner, a_id, AssetKind::Scene); };
    result.requestPrefab = [this](auto a_owner, auto a_id) { return request(a_owner, a_id, AssetKind::Prefab); };
    result.preparePool = [this](auto a_owner, auto a_id, auto a_settings)
    { return prepare_pool(a_owner, a_id, a_settings); };
    result.poolStats = [this](std::uint64_t a_ticket)
    {
        auto found = m_requests.find(a_ticket);
        if (found == m_requests.end() || !found->second.pool || found->second.willUnload)
        {
            return Result<ObjectPoolStats>::failure({ErrorCategory::InvalidState, "SceneStreaming.pool_not_ready"});
        }
        return found->second.pool->statistics();
    };
    result.acquirePool = [this](auto a_ticket) { return acquire_pool(a_ticket); };
    result.returnToPool = [this](SceneInstanceHandle a_instance)
    {
        for (auto &[ticket, entry] : m_requests)
        {
            if (entry.pool)
            {
                if (const auto lease = entry.pool->current_lease(a_instance))
                {
                    auto released = entry.pool->release(*lease);
                    return released.has_value() ? Result<bool>::success(true) : Result<bool>::failure(*released.try_error());
                }
            }
        }
        return Result<bool>::success(false);
    };
    result.status = [this](auto a_ticket) { return status(a_ticket); };
    result.ownsRequest = [this](auto a_ticket, SceneInstanceHandle a_owner)
    {
        const auto found = m_requests.find(a_ticket);
        return found != m_requests.end() ? found->second.owner == a_owner : cancelled_owner(a_ticket) == a_owner;
    };
    result.instance = [this](auto a_ticket) { return instance(a_ticket); };
    result.cancel = [this](auto a_ticket) { return cancel(a_ticket); };
    result.unload = [this](auto a_instance) { return unload(a_instance); };
    result.visualAsset = [this](auto a_target, auto a_owner, auto a_slot, auto a_operation, auto a_id)
    { return change_visual(a_target, a_owner, a_slot, a_operation, a_id); };
    result.replaceEffect = [this](auto a_target, auto a_owner, auto a_id)
    { return change_effect(a_target, a_owner, a_id); };
    result.retainMaterial = [this](auto a_owner, auto a_material)
    { return retain_material(a_owner, std::move(a_material)); };
    result.validateEffectParameter = [this](std::string_view a_id, std::string_view a_name)
    {
        const auto nodes = effect_nodes(a_id);
        if (!nodes.has_value())
        {
            return Result<void>::failure(*nodes.try_error());
        }
        bool found = false;
        auto visited = visit_effect_inputs(*nodes.try_value(),
            [this](std::string_view a_child) { return effect_nodes(a_child); },
            [&](const EffectModule &a_module) { found |= a_module.parameter == a_name; });
        if (!visited.has_value() || found)
        {
            return visited;
        }
        return Result<void>::failure({ErrorCategory::InvalidArgument,
                                      "Script.effect.unknown_parameter:" + std::string(a_name)});
    };
    return result;
}

Result<std::uint64_t> SceneStreaming::request(SceneInstanceHandle a_owner, std::string_view a_id, AssetKind a_kind)
{
    using ticketResult = Result<std::uint64_t>;
    auto expired = m_requests.end();
    bool expireCancelled = false;
    if (m_requests.size() + m_cancelled.size() >= k_maxRequests)
    {
        // 圧縮前と同じく、終了した要求のうち最も古い番号だけを期限切れにする
        expired = std::ranges::find_if(m_requests, [](const auto &a_entry)
        {
            return a_entry.second.status == CUE_SCRIPT_ASSET_FAILED ||
                   a_entry.second.status == CUE_SCRIPT_ASSET_CANCELLED;
        });
        expireCancelled = !m_cancelled.empty() &&
                          (expired == m_requests.end() || m_cancelled.front().ticket < expired->first);
        if (!expireCancelled && expired == m_requests.end())
        {
            return ticketResult::failure({ErrorCategory::InvalidState, "SceneStreaming.request_limit"});
        }
    }
    if (m_nextTicket == (std::numeric_limits<std::uint64_t>::max)())
    {
        return ticketResult::failure({ErrorCategory::InvalidState, "SceneStreaming.ticket_limit"});
    }
    auto id = AssetId::parse(a_id, a_kind);
    if (!id.has_value())
    {
        return ticketResult::failure(*id.try_error());
    }
    // 先に所有先を確保し、予算不足で I/O やチケットだけが残らないようにする
    try
    {
        // 返却・破棄の途中でメモリを要求しない。読み込みを行わないゲームでは確保しない
        m_cancelled.reserve(k_maxRequests);
        auto entry = m_requests.try_emplace(m_nextTicket).first;
        auto queued = m_assets.request(*id.try_value());
        if (!queued.has_value())
        {
            m_requests.erase(entry);
            return ticketResult::failure(*queued.try_error());
        }
        entry->second.owner = a_owner;
        entry->second.file = queued.take_value();
        // 不正な ID や予算不足で受付に失敗したときは、従来の照会結果を失効させない
        if (expireCancelled)
        {
            m_cancelled.erase(m_cancelled.begin());
        }
        else if (expired != m_requests.end())
        {
            m_requests.erase(expired);
        }
        return ticketResult::success(m_nextTicket++);
    }
    catch (const std::bad_alloc &)
    {
        m_requests.erase(m_nextTicket);
        return ticketResult::failure({ErrorCategory::PlatformFailure, "SceneStreaming.request_budget"});
    }
}

void SceneStreaming::compact_cancelled() noexcept
{
    if (!m_hasCancelled)
    {
        return;
    }
    // 走査・停止通知が終わってから移す。破棄順は発行順と異なるため番号順に並べる
    for (auto it = m_requests.begin(); it != m_requests.end();)
    {
        if (it->second.status != CUE_SCRIPT_ASSET_CANCELLED)
        {
            ++it;
            continue;
        }
        const auto pos = std::ranges::lower_bound(m_cancelled, it->first, {}, &CancelledRequest::ticket);
        m_cancelled.insert(pos, CancelledRequest{it->first, it->second.owner});
        it = m_requests.erase(it);
    }
    m_hasCancelled = false;
}

std::optional<SceneInstanceHandle> SceneStreaming::cancelled_owner(std::uint64_t a_ticket) const noexcept
{
    const auto found = std::ranges::lower_bound(m_cancelled, a_ticket, {}, &CancelledRequest::ticket);
    if (found == m_cancelled.end() || found->ticket != a_ticket)
    {
        return std::nullopt;
    }
    return found->owner;
}

Result<std::uint32_t> SceneStreaming::status(std::uint64_t a_ticket) const
{
    const auto found = m_requests.find(a_ticket);
    if (found == m_requests.end())
    {
        if (cancelled_owner(a_ticket))
        {
            return Result<std::uint32_t>::success(CUE_SCRIPT_ASSET_CANCELLED);
        }
        return Result<std::uint32_t>::failure({ErrorCategory::InvalidArgument, "SceneStreaming.ticket"});
    }
    const auto &request = found->second;
    if (request.pool && request.willUnload)
    {
        return Result<std::uint32_t>::success(CUE_SCRIPT_ASSET_CANCELLED);
    }
    if (request.pool && request.error)
    {
        return Result<std::uint32_t>::success(CUE_SCRIPT_ASSET_FAILED);
    }
    return Result<std::uint32_t>::success(request.status);
}

Result<SceneInstanceHandle> SceneStreaming::instance(std::uint64_t a_ticket) const
{
    const auto found = m_requests.find(a_ticket);
    if (found == m_requests.end())
    {
        if (cancelled_owner(a_ticket))
        {
            return Result<SceneInstanceHandle>::failure(
                {ErrorCategory::InvalidState, "SceneStreaming.instance_unavailable"});
        }
        return Result<SceneInstanceHandle>::failure({ErrorCategory::InvalidArgument, "SceneStreaming.ticket"});
    }
    const auto &request = found->second;
    return request.instance ? Result<SceneInstanceHandle>::success(*request.instance)
                            : Result<SceneInstanceHandle>::failure(request.error.value_or(
                                  Error{ErrorCategory::InvalidState, "SceneStreaming.instance_unavailable"}));
}

Result<void> SceneStreaming::cancel(std::uint64_t a_ticket)
{
    const auto found = m_requests.find(a_ticket);
    if (found == m_requests.end() && cancelled_owner(a_ticket))
    {
        return Result<void>::success();
    }
    if (found == m_requests.end() || found->second.instance)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneStreaming.cancel"});
    }
    // 公開済みのプールは Script 実行中に破棄せず、描画資源の公開を切り替えてから回収する
    if (found->second.pool)
    {
        found->second.willUnload = true;
        return Result<void>::success();
    }
    finish(found->second, CUE_SCRIPT_ASSET_CANCELLED);
    return Result<void>::success();
}

Result<void> SceneStreaming::unload(SceneInstanceHandle a_instance)
{
    if (m_startup == a_instance)
    {
        m_willUnloadStartup = true;
        return Result<void>::success();
    }
    const auto found = std::ranges::find_if(m_requests, [&](const auto &a_entry)
    { return a_entry.second.instance == a_instance; });
    if (found == m_requests.end())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneStreaming.unload"});
    }
    found->second.willUnload = true;
    return Result<void>::success();
}

Result<void> SceneStreaming::retain_material(SceneInstanceHandle a_owner,
                                              std::shared_ptr<const MaterialResource> a_material)
{
    AssetSet *assets = nullptr;
    if (m_startup == a_owner && !m_willUnloadStartup)
    {
        assets = &m_startupAssets;
    }
    else
    {
        const auto found = std::ranges::find_if(m_requests, [&](const auto &a_entry)
        { return a_entry.second.owns(a_owner) && !a_entry.second.willUnload; });
        if (found != m_requests.end())
        {
            assets = &found->second.assets;
        }
    }
    if (!assets || !a_material)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneStreaming.material_owner"});
    }
    if (std::ranges::find(assets->materials, a_material) != assets->materials.end())
    {
        return Result<void>::success();
    }
    assets->materials.push_back(std::move(a_material));
    try
    {
        auto updated = publish();
        if (!updated.has_value())
        {
            assets->materials.pop_back();
        }
        return updated;
    }
    catch (...)
    {
        assets->materials.pop_back();
        throw;
    }
}

Result<SceneStreaming::ParsedDefinition> SceneStreaming::parse_definition(const resourceValue &a_resource,
    const std::function<Result<Scene>(const SceneResource &)> &a_parseScene)
{
    using parseResult = Result<ParsedDefinition>;
    ParsedDefinition definition;
    const Scene *scene = nullptr;
    if (const auto *file = std::get_if<std::shared_ptr<const SceneResource>>(&a_resource); file && *file)
    {
        auto parsed = a_parseScene ? a_parseScene(**file) : parse_scene_resource(**file);
        if (!parsed.has_value())
        {
            return parseResult::failure(*parsed.try_error());
        }
        definition.value.emplace<Scene>(parsed.take_value());
        scene = &std::get<Scene>(definition.value);
    }
    else if (const auto *file = std::get_if<std::shared_ptr<const PrefabResource>>(&a_resource); file && *file)
    {
        auto parsed = Prefab::parse_resource(**file);
        if (!parsed.has_value())
        {
            return parseResult::failure(*parsed.try_error());
        }
        definition.value.emplace<Prefab>(parsed.take_value());
        scene = &std::get<Prefab>(definition.value).objects();
    }
    if (!scene)
    {
        return parseResult::failure({ErrorCategory::InvalidState, "SceneStreaming.resource_kind"});
    }
    auto dependencies = scene->direct_dependencies(SceneDependencyUsage::Streaming);
    if (!dependencies.has_value())
    {
        return parseResult::failure(*dependencies.try_error());
    }
    definition.dependencies = dependencies.take_value();
    return parseResult::success(std::move(definition));
}

Result<bool> SceneStreaming::prepare_definition(Request &a_request)
{
    using readyResult = Result<bool>;
    if (a_request.parse)
    {
        auto &work = *a_request.parse;
        auto status = m_config.jobs->status(work.job);
        if (!status.has_value())
        {
            return readyResult::failure(*status.try_error());
        }
        if (*status.try_value() == JobStatus::Pending || *status.try_value() == JobStatus::Running)
        {
            return readyResult::success(false);
        }
        // すでに完了した Job だけから結果を取り出す。失敗時は解析側の診断を引き継ぐ
        auto done = m_config.jobs->wait(work.job);
        if (!done.has_value())
        {
            return readyResult::failure(*done.try_error());
        }
        a_request.definition = std::move(*work.output);
        a_request.parse.reset();
        return readyResult::success(true);
    }
    auto polled = a_request.file.poll();
    if (!polled.has_value())
    {
        return readyResult::failure(*polled.try_error());
    }
    if (!*polled.try_value())
    {
        return readyResult::success(false);
    }
    auto &resource = **polled.try_value();
    if (m_config.jobs && m_config.jobs->worker_count())
    {
        ParseWork work{{}, {}, std::make_shared<ParsedDefinition>()};
        // Job は本文・設定・書込先だけを所有し、Session や World の寿命から独立させる
        auto job = m_config.jobs->submit(
            [output = work.output, input = std::move(resource), parse = m_config.parseScene,
             stop = work.stop.get_token()](std::stop_token a_stop)
            {
                if (a_stop.stop_requested() || stop.stop_requested())
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "SceneStreaming.cancelled"});
                }
                auto parsed = parse_definition(input, parse);
                if (!parsed.has_value())
                {
                    return Result<void>::failure(*parsed.try_error());
                }
                *output = parsed.take_value();
                return Result<void>::success();
            });
        if (!job.has_value())
        {
            if (job.try_error()->operation == "JobSystem.submit.full")
            {
                return readyResult::success(false);
            }
            return readyResult::failure(*job.try_error());
        }
        work.job = job.take_value();
        a_request.parse.emplace(std::move(work));
        a_request.file = {};
        return readyResult::success(false);
    }
    auto parsed = parse_definition(resource, m_config.parseScene);
    if (!parsed.has_value())
    {
        return readyResult::failure(*parsed.try_error());
    }
    a_request.definition = parsed.take_value();
    a_request.file = {};
    return readyResult::success(true);
}

Result<bool> SceneStreaming::prepare(Request &a_request)
{
    using readyResult = Result<bool>;
    if (std::holds_alternative<std::monostate>(a_request.definition.value))
    {
        auto parsed = prepare_definition(a_request);
        if (!parsed.has_value() || !*parsed.try_value())
        {
            return parsed;
        }
    }
    // 依存要求を送る前に作業領域を確保する。失敗は対象の要求に限定し、実行中の Scene を残す
    try
    {
        a_request.dependencies.reserve(a_request.definition.dependencies.size());
    }
    catch (const std::bad_alloc &)
    {
        return readyResult::failure({ErrorCategory::PlatformFailure, "SceneStreaming.dependency_budget"});
    }
    while (a_request.dependencyIndex < a_request.definition.dependencies.size())
    {
        auto dependency = m_assets.request(a_request.definition.dependencies[a_request.dependencyIndex]);
        if (!dependency.has_value())
        {
            if (dependency.try_error()->operation == "ResourceManager.queue_full")
            {
                break;
            }
            return readyResult::failure(*dependency.try_error());
        }
        a_request.dependencies.push_back(dependency.take_value());
        ++a_request.dependencyIndex;
    }
    // Effect と Scene の双方から参照される Model は、既定 Material を含め同じ公開世代へまとめる
    const auto addModel = [&](std::shared_ptr<const ModelResource> a_model)
    {
        if (a_model->material)
        {
            a_request.assets.materials.push_back(a_model->material);
        }
        for (const auto &material : a_model->materials)
        {
            if (material)
            {
                a_request.assets.materials.push_back(material);
            }
        }
        a_request.assets.models.push_back(std::move(a_model));
    };
    // 空き Queue に先行投入してから完了分だけを保持する。資源数に比例した Frame 待機を避ける
    for (std::size_t index = 0; index < a_request.dependencies.size();)
    {
        auto polled = a_request.dependencies[index].poll();
        if (!polled.has_value())
        {
            return readyResult::failure(*polled.try_error());
        }
        if (!*polled.try_value())
        {
            ++index;
            continue;
        }
        auto &resource = **polled.try_value();
        if (auto *model = std::get_if<std::shared_ptr<const ModelResource>>(&resource); model && *model)
        {
            addModel(std::move(*model));
        }
        else if (auto *material = std::get_if<std::shared_ptr<const MaterialResource>>(&resource); material && *material)
        {
            a_request.assets.materials.push_back(std::move(*material));
        }
        else if (const auto *effect = std::get_if<std::shared_ptr<const EffectResource>>(&resource); effect && *effect)
        {
            for (const auto &particleModel : (*effect)->models)
            {
                addModel(particleModel);
            }
            const auto &overrides = (*effect)->materials;
            a_request.assets.materials.insert(a_request.assets.materials.end(), overrides.begin(), overrides.end());
            for (const auto &texture : (*effect)->textures)
            {
                if (!texture || texture->data.isCube)
                {
                    return readyResult::failure({ErrorCategory::InvalidArgument, "SceneStreaming.effect_texture"});
                }
                a_request.sprites.push_back(texture);
            }
            a_request.effects.push_back(*effect);
        }
        else if (auto *texture = std::get_if<std::shared_ptr<const TextureResource>>(&resource); texture && *texture)
        {
            const auto *scene = std::get_if<Scene>(&a_request.definition.value);
            const bool isSkybox = scene && scene->descriptor().skybox &&
                                  scene->descriptor().skybox->textureAssetId == (*texture)->assetId;
            if (isSkybox && (*texture)->data.isCube)
            {
                // UI の 2D Texture と区別し、Scene 公開前に Skybox と IBL の所有権も確定する
                a_request.skybox.texture = std::move(*texture);
            }
            else if (isSkybox || (*texture)->data.isCube)
            {
                return readyResult::failure({ErrorCategory::InvalidArgument,
                    isSkybox ? "SceneStreaming.skybox_not_cubemap" : "SceneStreaming.ui_texture"});
            }
            else
            {
                a_request.sprites.push_back(std::move(*texture));
            }
        }
        else
        {
            return readyResult::failure({ErrorCategory::InvalidState, "SceneStreaming.dependency_kind"});
        }
        if (index != a_request.dependencies.size() - 1)
        {
            a_request.dependencies[index] = std::move(a_request.dependencies.back());
        }
        a_request.dependencies.pop_back();
    }
    return readyResult::success(a_request.dependencyIndex == a_request.definition.dependencies.size() &&
                                a_request.dependencies.empty());
}

Result<bool> SceneStreaming::activate(World &a_world, const ScriptSystem &a_scripts, Request &a_request)
{
    using R = Result<bool>;
    auto *prefab = std::get_if<Prefab>(&a_request.definition.value);
    const auto &scene = prefab ? prefab->objects() : std::get<Scene>(a_request.definition.value);
    if (!m_preparedAssets)
    {
        auto valid = a_scripts.validate_scene(scene);
        if (!valid.has_value())
        {
            return R::failure(*valid.try_error());
        }
    }
    const bool canPrepare = m_config.prepareAssets.begin && m_config.prepareAssets.poll &&
                            m_config.prepareAssets.commit && m_config.prepareAssets.cancel;
    if (canPrepare)
    {
        auto ready = prepare_assets(a_request);
        if (!ready.has_value() || !*ready.try_value())
        {
            return ready;
        }
    }
    // 追加の確保は World へ公開する前に済ませ、製品 App では Inspector 用の複製を保持しない
    if (!prefab)
    {
        a_request.skybox.settings = scene.descriptor().skybox;
        auto timelines = a_request.timelines.initialize(scene);
        if (!timelines.has_value())
        {
            return R::failure(*timelines.try_error());
        }
        if (m_config.hasPlayInspector)
        {
            a_request.inspectedScene = std::make_shared<const Scene>(scene);
        }
        if (!scene.descriptor().navigationBake.empty())
        {
            // Play は検査用 Scene の文字列を共有する。製品 App は Bake のみを保持する
            a_request.navigationBake = a_request.inspectedScene
                ? std::shared_ptr<const std::string>(a_request.inspectedScene,
                                                     &a_request.inspectedScene->descriptor().navigationBake)
                : std::make_shared<const std::string>(scene.descriptor().navigationBake);
        }
    }
    std::optional<SceneInstanceHandle> instance;
    if (a_request.poolSettings)
    {
        // GameObject 一つで全子孫を配置できるよう、プール用の Prefab は単一ルートを要求する
        const auto &objects = scene.descriptor().objects;
        const auto root = [](const auto &a_object) { return !a_object.parentObjectId; };
        if (!prefab || std::ranges::count_if(objects, root) != 1)
        {
            return R::failure({ErrorCategory::InvalidArgument, "SceneStreaming.pool_single_root"});
        }
        auto created = create_prefab_pool(*prefab, a_world, *a_request.poolSettings);
        if (!created.has_value())
        {
            return R::failure(*created.try_error());
        }
        a_request.pool = created.take_value();
    }
    else
    {
        auto created = prefab ? instantiate_prefab(*prefab, a_world) : instantiate_scene(scene, a_world);
        if (!created.has_value())
        {
            return R::failure(*created.try_error());
        }
        instance = created.take_value();
    }
    const auto rollback = [&]()
    {
        a_request.pool.reset();
        return instance ? a_world.destroy_scene_instance(*instance) : Result<void>::success();
    };
    // Script は次の World 更新で初めて起動する。途中失敗した Instance は先に回収する
    try
    {
        auto published = instance ? attach_scene_scripts(scene, a_world, *instance) : Result<void>::success();
        if (published.has_value() && m_preparedAssets)
        {
            published = m_config.prepareAssets.commit();
            if (published.has_value())
            {
                m_published = std::move(m_preparedAssets->assets);
                m_preparedAssets.reset();
            }
        }
        else if (published.has_value() && !canPrepare)
        {
            published = publish(&a_request);
        }
        if (!published.has_value())
        {
            auto removed = rollback();
            return R::failure(removed.has_value() ? std::move(*published.try_error())
                                                 : std::move(*removed.try_error()));
        }
    }
    catch (...)
    {
        auto removed = rollback();
        if (!removed.has_value())
        {
            return R::failure(std::move(*removed.try_error()));
        }
        throw;
    }
    const auto &descriptor = scene.descriptor();
    a_request.isPrefab = prefab != nullptr;
    if (!prefab && descriptor.ambientLight)
    {
        a_request.ambient = RenderAmbientLight{descriptor.ambientLight->color, descriptor.ambientLight->intensity};
    }
    a_request.instance = instance;
    a_request.status = CUE_SCRIPT_ASSET_READY;
    a_request.definition = {};
    std::pmr::vector<ResourceRequest>{a_request.dependencies.get_allocator()}.swap(a_request.dependencies);
    return R::success(true);
}

Result<bool> SceneStreaming::prepare_assets(Request &a_request)
{
    using R = Result<bool>;
    if (!m_preparedAssets)
    {
        auto next = collect_assets(&a_request, false);
        if (next.models == m_published.models && next.materials == m_published.materials)
        {
            return R::success(true);
        }
        auto started = m_config.prepareAssets.begin(next.models, next.materials);
        if (!started.has_value())
        {
            return R::failure(std::move(*started.try_error()));
        }
        m_preparedAssets.emplace(PreparedAssets{&a_request, std::move(next)});
    }
    return m_config.prepareAssets.poll();
}

void SceneStreaming::cancel_prepared_assets()
{
    if (m_preparedAssets)
    {
        m_config.prepareAssets.cancel();
        m_preparedAssets.reset();
    }
}

SceneStreaming::AssetSet SceneStreaming::collect_assets(const Request *a_addition, bool a_applyUnloads) const
{
    std::map<std::string_view, std::shared_ptr<const ModelResource>> models;
    std::map<std::string_view, std::shared_ptr<const MaterialResource>> materials;
    const auto collect = [&](const AssetSet &a_assets)
    {
        for (const auto &model : a_assets.models)
        {
            models.try_emplace(model->asset.assetId, model);
        }
        for (const auto &material : a_assets.materials)
        {
            materials.try_emplace(material->material.assetId, material);
        }
    };
    if (m_startup && !(a_applyUnloads && m_willUnloadStartup))
    {
        collect(m_startupAssets);
    }
    for (const auto &[ticket, request] : m_requests)
    {
        if (((request.instance || request.pool) && !(a_applyUnloads && request.willUnload)) || &request == a_addition)
        {
            collect(request.assets);
        }
    }
    // 置換される旧資源は他の Entity や Scene が参照している場合のみ次世代に残す
    const auto replacing = std::ranges::find_if(m_visualChanges, [&](const auto &a_change)
    { return &a_change.candidate == a_addition; });
    for (const auto &change : m_visualChanges)
    {
        if (a_applyUnloads && will_unload(change.owner))
        {
            continue;
        }
        if (&change.candidate == a_addition)
        {
            collect(change.candidate.assets);
        }
        else if (replacing == m_visualChanges.end() || replacing->slot >= 0 || replacing->target != change.target)
        {
            collect(change.active);
        }
    }
    AssetSet next;
    for (const auto &change : m_effectChanges)
    {
        if (!change.active)
        {
            continue;
        }
        if (a_applyUnloads && will_unload(change.owner))
        {
            continue;
        }
        // 動的 Mesh と全 Material も同じ候補世代へ含める。重複 ID は上で登録済みのものを共有する
        for (const auto &model : change.active->models)
        {
            models.try_emplace(model->asset.assetId, model);
            if (model->material)
            {
                materials.try_emplace(model->material->material.assetId, model->material);
            }
            for (const auto &material : model->materials)
            {
                if (material)
                {
                    materials.try_emplace(material->material.assetId, material);
                }
            }
        }
        for (const auto &material : change.active->materials)
        {
            materials.try_emplace(material->material.assetId, material);
        }
    }
    next.models.reserve(models.size());
    next.materials.reserve(materials.size());
    for (auto &[id, value] : models)
    {
        next.models.push_back(std::move(value));
    }
    for (auto &[id, value] : materials)
    {
        next.materials.push_back(std::move(value));
    }
    return next;
}

Result<void> SceneStreaming::publish(const Request *a_addition, bool a_applyUnloads)
{
    auto next = collect_assets(a_addition, a_applyUnloads);
    if (!m_config.publishAssets)
    {
        // 描画を Editor に委譲する Play も Clip の長さを同じ公開世代から解決する
        m_published = std::move(next);
        return Result<void>::success();
    }
    if (next.models == m_published.models && next.materials == m_published.materials)
    {
        return Result<void>::success();
    }
    // Unload や Script の Material 変更は現在の世代を基準にする。準備中の候補は次回に組み直す
    cancel_prepared_assets();
    auto published = m_config.publishAssets(next.models, next.materials, a_applyUnloads);
    if (published.has_value())
    {
        m_published = std::move(next);
    }
    return published;
}

void SceneStreaming::finish(Request &a_request, std::uint32_t a_status, std::optional<Error> a_error)
{
    if (m_preparedAssets && m_preparedAssets->request == &a_request)
    {
        cancel_prepared_assets();
    }
    if (a_request.parse)
    {
        a_request.parse->stop.request_stop();
    }
    // 完了後も要求元が結果を照会できるよう、所有者の世代だけは同じチケットに残す
    const auto owner = a_request.owner;
    a_request.pool.reset();
    a_request = {};
    a_request.owner = owner;
    a_request.status = a_status;
    a_request.error = std::move(a_error);
    m_hasCancelled |= a_status == CUE_SCRIPT_ASSET_CANCELLED;
}

Result<void> SceneStreaming::advance(World &a_world, ScriptSystem &a_scripts)
{
    try
    {
        // 最後の Object を破棄した Prefab は明示 Unload と同じ手順で要求枠と描画資源を返す
        // 通常の Scene は空でも環境等を所有できるので自動では解放しない
        for (auto &[ticket, request] : m_requests)
        {
            if (request.isPrefab && request.instance && !request.willUnload)
            {
                auto occupied = a_world.has_entities(*request.instance);
                if (!occupied.has_value())
                {
                    return Result<void>::failure(*occupied.try_error());
                }
                request.willUnload = !*occupied.try_value() || (request.isTimelineSpawn && will_unload(request.owner));
            }
        }
        auto pools = advance_pools(a_world);
        if (!pools.has_value())
        {
            return pools;
        }
        const auto hasUnload = m_willUnloadStartup || std::ranges::any_of(m_requests, [](const auto &a_entry)
        { return a_entry.second.willUnload; });
        if (hasUnload)
        {
            // 以前の描画 Frame は自分の資源世代を維持したまま、後続 Frame の公開先だけを置き換える
            auto published = publish(nullptr, true);
            if (!published.has_value())
            {
                return is_renderer_busy(*published.try_error()) ? Result<void>::success() : std::move(published);
            }
            if (m_willUnloadStartup)
            {
                auto ended = end_effects(a_world, a_scripts, m_startup);
                if (!ended.has_value())
                {
                    return ended;
                }
                auto destroyed = a_world.destroy_scene_instance(*m_startup);
                if (!destroyed.has_value())
                {
                    return destroyed;
                }
                m_startup.reset();
                m_startupAssets = {};
                m_config.startupEffects.clear();
                m_willUnloadStartup = false;
            }
            for (auto &[ticket, request] : m_requests)
            {
                if (request.willUnload)
                {
                    if (request.pool)
                    {
                        finish(request, CUE_SCRIPT_ASSET_CANCELLED);
                        continue;
                    }
                    auto ended = end_effects(a_world, a_scripts, request.instance);
                    if (!ended.has_value())
                    {
                        return ended;
                    }
                    auto destroyed = a_world.destroy_scene_instance(*request.instance);
                    if (!destroyed.has_value())
                    {
                        return destroyed;
                    }
                    finish(request, CUE_SCRIPT_ASSET_CANCELLED);
                }
            }
        }
        auto visual = advance_visuals(a_world);
        if (!visual.has_value())
        {
            return visual;
        }
        auto changed = advance_effect_changes(a_world, a_scripts);
        if (!changed.has_value())
        {
            return changed;
        }
        bool attemptedActivation = false;
        for (auto &[ticket, request] : m_requests)
        {
            if (request.status != CUE_SCRIPT_ASSET_LOADING)
            {
                continue;
            }
            const auto owner = a_world.is_alive(request.owner);
            if (!owner.has_value())
            {
                return Result<void>::failure(*owner.try_error());
            }
            if (!*owner.try_value())
            {
                // 要求元が外れた更新では、I/O が完了済みでも新しい Instance を公開しない
                finish(request, CUE_SCRIPT_ASSET_CANCELLED);
                continue;
            }
            if (attemptedActivation || (m_preparedAssets && m_preparedAssets->request != &request))
            {
                continue;
            }
            auto prepared = prepare(request);
            if (!prepared.has_value())
            {
                finish(request, CUE_SCRIPT_ASSET_FAILED, std::move(*prepared.try_error()));
            }
            else if (*prepared.try_value())
            {
                auto activated = activate(a_world, a_scripts, request);
                if (!activated.has_value())
                {
                    if (!is_renderer_busy(*activated.try_error()))
                    {
                        finish(request, CUE_SCRIPT_ASSET_FAILED, std::move(*activated.try_error()));
                    }
                }
                // 残りは要求元の取消だけを確認し、同じ更新で描画世代を組み直さない
                attemptedActivation = true;
            }
        }
        compact_cancelled();
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "SceneStreaming.allocation"});
    }
}
} // namespace cue
