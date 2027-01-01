#include <Editor/EditorApplication.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory_resource>
#include <new>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <Assets/BuiltinMesh.h>
#include <Assets/ModelAsset.h>
#include <Foundation/CpuMemory.h>
#include <Foundation/ScopedFlag.h>
#include <Foundation/Uuid.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/NestedPrefab.h>
#include <Scene/Prefab.h>
#include <SceneRuntime/RenderSceneExtraction.h>
#include <SceneRuntime/SceneInstantiation.h>

namespace cue
{
namespace
{
/// @brief 編集を適用する前に保存用の本文を検証し、上限を超えた文書の場所を診断に残す
Result<std::string> serialize_document(const auto &a_definition, const Path *a_file)
{
    auto text = a_definition.serialize();
    if (auto *error = text.try_error(); error && error->operation == "Scene.serialize.size")
    {
        error->operation += ": " + (a_file ? a_file->utf8() : std::string("Untitled")) + " > " +
                            std::to_string(Scene::k_maxFileBytes) + " bytes";
    }
    return text;
}

/// @brief 名前と属性の正本から Object の位置を検索する
std::size_t find_object(const SceneDescriptor &a_scene, std::string_view a_id) noexcept
{
    for (std::size_t index = 0; index < a_scene.objects.size(); ++index)
        if (a_scene.objects[index].objectId == a_id)
        {
            return index;
        }
    return a_scene.objects.size();
}

/// @brief 定義順に依存せず複数の部分木を一度ずつ辿る。再帰を使わず深いモデル階層にも対応する
std::vector<bool> subtree_mask(const Scene &a_scene, std::size_t a_root, const SceneDocument *a_selection)
{
    const auto &objects = a_scene.descriptor().objects;
    const auto count = objects.size();
    const auto parents = a_scene.parents();
    std::vector<bool> included(count, false);
    // Undo に渡す選択結果から、部分木を辿る間だけ必要な隣接リストを分離する
    CpuScratch scratch(CpuMemoryUse::Editor);
    std::pmr::vector<std::size_t> firstChild(count, count, scratch.resource());
    std::pmr::vector<std::size_t> nextSibling(count, count, scratch.resource());
    std::pmr::vector<std::size_t> pending(scratch.resource());
    for (std::size_t index = 0; index < count; ++index)
    {
        if (index == a_root || (a_selection && a_selection->is_selected(objects[index].objectId)))
        {
            included[index] = true;
            pending.push_back(index);
        }
        else if (!parents.empty() && parents[index])
        {
            // 明示した根は親から辿る必要がないため、選択が重なる場合も子を二度処理しない
            const auto parent = *parents[index];
            nextSibling[index] = firstChild[parent];
            firstChild[parent] = index;
        }
    }
    while (!pending.empty())
    {
        const auto parent = pending.back();
        pending.pop_back();
        for (auto child = firstChild[parent]; child != count; child = nextSibling[child])
        {
            included[child] = true;
            pending.push_back(child);
        }
    }
    return included;
}

/// @brief 保存値の厳密一致を用い、入力していない回転や Scale を変更しない
bool same_transform(const math::floatTransform &a_left, const math::floatTransform &a_right) noexcept
{
    return a_left.position == a_right.position && a_left.rotation.x == a_right.rotation.x &&
           a_left.rotation.y == a_right.rotation.y && a_left.rotation.z == a_right.rotation.z &&
           a_left.rotation.w == a_right.rotation.w && a_left.scale == a_right.scale;
}

/// @brief 編集の呼出元が対処できる状態 Error を作る
Error operation_error(const char *a_operation)
{
    return {ErrorCategory::InvalidState, a_operation};
}

/// @brief 区切り末尾だけを除き、大小文字を区別する FileSystem でも境界を広げない
std::string comparison_path(std::string a_text)
{
    while (a_text.size() > 1 && a_text.back() == '/')
    {
        a_text.pop_back();
    }
    return a_text;
}

/// @brief 同じ階層を別の場所から取り込んでも、元の連番から新しい表示名を採番する
std::string unique_object_name(std::span<const SceneObjectDescriptor> a_objects, std::string_view a_name,
                               const SceneObjectDescriptor *a_except = nullptr)
{
    const auto collides = [&](std::string_view a_candidate)
    {
        return std::ranges::any_of(a_objects, [&](const SceneObjectDescriptor &a_object)
        {
            return &a_object != a_except && a_object.name == a_candidate;
        });
    };
    std::string name(a_name);
    if (collides(name))
    {
        const auto suffixStart = a_name.rfind('(');
        if (suffixStart != std::string_view::npos && suffixStart > 0 && a_name.ends_with(')') &&
            suffixStart + 2 < a_name.size() &&
            a_name.substr(suffixStart + 1, a_name.size() - suffixStart - 2).find_first_not_of("0123456789") ==
                std::string_view::npos)
        {
            a_name = a_name.substr(0, suffixStart);
        }
        for (std::size_t suffix = 1; collides(name); ++suffix)
        {
            name = std::string(a_name) + '(' + std::to_string(suffix) + ')';
        }
    }
    return name;
}

/// @brief Prefab で解決できる Object 参照だけを保存する
Result<void> validate_prefab_references(const SceneDescriptor &a_descriptor)
{
    for (const auto &object : a_descriptor.objects)
    {
        if (object.camera && object.camera->rail)
        {
            const auto &rail = *object.camera->rail;
            if (find_object(a_descriptor, rail.splineId) == a_descriptor.objects.size() ||
                (!rail.lookAtId.empty() && find_object(a_descriptor, rail.lookAtId) == a_descriptor.objects.size()))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.prefab.external_reference"});
            }
        }
        for (const auto &script : object.scripts)
        {
            for (const auto &property : script.properties)
            {
                if (property.kind == ScriptPropertyKind::Object && !property.text.empty() &&
                    find_object(a_descriptor, property.text) == a_descriptor.objects.size())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.prefab.external_reference"});
                }
            }
        }
    }
    return Result<void>::success();
}
} // namespace

struct EditorApplication::PreparedPreview final
{
    std::unique_ptr<World> world;
    SceneInstanceHandle instance;
};

EditorApplication::EditorApplication(CreateToken) noexcept : m_owner(std::this_thread::get_id())
{
}

EditorApplication::~EditorApplication()
{
    // 明示 shutdown で診断を返し、破棄中の Allocation 失敗も最後の World RAII に委ねる
    try
    {
        auto stopped = shutdown();
        (void)stopped;
    }
    catch (...)
    {
    }
}

Result<std::unique_ptr<EditorApplication>> EditorApplication::create(std::optional<Scene> a_initialScene,
                                                                     EditorApplicationConfig a_config)
{
    using AppResult = Result<std::unique_ptr<EditorApplication>>;
    try
    {
        if (a_config.contentRoot && !a_config.contentRoot->is_absolute())
        {
            return AppResult::failure({ErrorCategory::InvalidArgument, "Editor.create.content_root"});
        }
        if (a_config.sceneFile &&
            (!a_config.sceneFile->is_absolute() || a_config.sceneFile->extension() != ".cuescene"))
            return AppResult::failure({ErrorCategory::InvalidArgument, "Editor.create.scene_file"});
        if (a_config.sceneFile && a_config.contentRoot &&
            !comparison_path(a_config.sceneFile->utf8())
                 .starts_with(comparison_path(a_config.contentRoot->utf8()) + '/'))
            return AppResult::failure({ErrorCategory::InvalidArgument, "Editor.create.outside_content"});
        auto app = std::make_unique<EditorApplication>(CreateToken{});
        app->m_config = std::move(a_config);
        const bool hasLoadedScene = a_initialScene.has_value();
        if (!a_initialScene)
        {
            auto created = app->make_new_scene("Untitled");
            if (!created.has_value())
            {
                return AppResult::failure(*created.try_error());
            }
            a_initialScene = created.take_value();
        }
        const auto &file = app->m_config.sceneFile;
        auto text = serialize_document(*a_initialScene, file ? &*file : nullptr);
        if (!text.has_value())
        {
            return AppResult::failure(*text.try_error());
        }
        // Document の割当と候補 World の生成を公開前に全て終える
        auto document = std::make_unique<SceneDocument>(SceneDocument::ConstructionKey{}, std::move(*a_initialScene),
                                                        text.take_value(), app->m_config.sceneFile, hasLoadedScene);
        auto preview = app->prepare_preview(document->scene());
        if (!preview.has_value())
        {
            return AppResult::failure(*preview.try_error());
        }
        app->m_document = std::move(document);
        app->replace_preview(preview.take_value());
        return AppResult::success(std::move(app));
    }
    catch (const std::bad_alloc &)
    {
        return AppResult::failure({ErrorCategory::PlatformFailure, "Editor.create.allocation"});
    }
    catch (...)
    {
        return AppResult::failure({ErrorCategory::PlatformFailure, "Editor.create.callback"});
    }
}

const SceneDocument &EditorApplication::document() const noexcept
{
    return *m_document;
}
bool EditorApplication::has_preview() const noexcept
{
    return std::this_thread::get_id() == m_owner && !m_isStopped && !m_isMutating && m_world != nullptr;
}
Result<SceneRenderSnapshot> EditorApplication::preview_snapshot(
    bool a_includeObjectIds, EditorPreviewCamera a_camera,
    const effectEmitterResolver &a_resolveEffect)
{
    auto synchronized = synchronize_preview();
    if (!synchronized.has_value())
    {
        return Result<SceneRenderSnapshot>::failure(*synchronized.try_error());
    }
    const ScopedFlag mutation(m_isMutating);
    // Scene 編集で World が再生成されても、永続 ID から現在の Entity を解決する
    const auto &scene = m_document->scene().descriptor();
    std::optional<EntityHandle> selected;
    if (a_camera == EditorPreviewCamera::GameView && !m_gameViewCameraId.empty())
    {
        const auto index = find_object(scene, m_gameViewCameraId);
        if (index < scene.objects.size() && scene.objects[index].camera)
        {
            auto entity = m_world->find_by_id(*m_instance, m_gameViewCameraId);
            if (!entity.has_value())
            {
                return Result<SceneRenderSnapshot>::failure(*entity.try_error());
            }
            selected = entity.take_value();
        }
    }
    const auto source = a_camera == EditorPreviewCamera::FirstActive ? SceneCameraSource::Preview
                                                                    : SceneCameraSource::Selected;
    auto snapshot = extract_render_scene(*m_world, a_includeObjectIds, source, std::nullopt, selected,
                                         a_resolveEffect);
    if (!snapshot.has_value())
    {
        return snapshot;
    }
    // Scene View は独自 Camera を使うため、Game View の Camera が未割当でも環境光を所有値で渡す
    if (const auto &ambient = scene.ambientLight)
    {
        snapshot.try_value()->ambientLight = RenderAmbientLight{ambient->color, ambient->intensity};
    }
    if (a_camera == EditorPreviewCamera::GameView && !snapshot.try_value()->camera)
    {
        m_gameViewCameraId.clear();
    }
    return snapshot;
}

Result<void> EditorApplication::select_game_view_camera(std::string_view a_objectId)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (a_objectId.empty())
    {
        m_gameViewCameraId.clear();
        return Result<void>::success();
    }
    const auto &scene = m_document->scene().descriptor();
    const auto index = find_object(scene, a_objectId);
    if (!m_world || !m_instance || index == scene.objects.size() || !scene.objects[index].camera)
    {
        return Result<void>::failure(operation_error("Editor.game_view.camera_unavailable"));
    }
    auto entity = m_world->find_by_id(*m_instance, a_objectId);
    if (!entity.has_value())
    {
        return Result<void>::failure(*entity.try_error());
    }
    auto active = m_world->is_active(*entity.try_value());
    if (!active.has_value())
    {
        return Result<void>::failure(*active.try_error());
    }
    if (!*active.try_value())
    {
        return Result<void>::failure(operation_error("Editor.game_view.camera_unavailable"));
    }
    try
    {
        m_gameViewCameraId.assign(a_objectId);
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.game_view.camera_selection_allocation"});
    }
}

std::string_view EditorApplication::game_view_camera_id() const noexcept
{
    return m_gameViewCameraId;
}
Result<const TransformComponent *> EditorApplication::find_preview_transform(std::string_view a_objectId) const
{
    using transformResult = Result<const TransformComponent *>;
    auto access = check_access();
    if (!access.has_value())
    {
        return transformResult::failure(*access.try_error());
    }
    if (!m_world || !m_instance)
    {
        return transformResult::failure(operation_error("Editor.preview.missing"));
    }
    auto entity = m_world->find_by_id(*m_instance, a_objectId);
    if (!entity.has_value())
    {
        return transformResult::failure(*entity.try_error());
    }
    return m_world->get_component<const TransformComponent>(*entity.try_value());
}

Result<math::floatTransform> EditorApplication::read_preview_transform(std::string_view a_objectId) const
{
    auto transform = find_preview_transform(a_objectId);
    return transform.has_value() ? Result<math::floatTransform>::success((*transform.try_value())->local())
                                 : Result<math::floatTransform>::failure(*transform.try_error());
}

Result<math::floatTransform> EditorApplication::read_preview_world_pose(std::string_view a_objectId) const
{
    auto transform = find_preview_transform(a_objectId);
    return transform.has_value() ? Result<math::floatTransform>::success((*transform.try_value())->world_pose())
                                 : Result<math::floatTransform>::failure(*transform.try_error());
}

Result<math::float4x4> EditorApplication::preview_world_matrix(std::size_t a_index) const
{
    using matrixResult = Result<math::float4x4>;
    const auto &scene = m_document->scene();
    const auto &objects = scene.descriptor().objects;
    const auto parents = scene.parents();
    // Transform のない Object は同期処理と同様に祖先の座標系を継承する
    while (a_index < objects.size())
    {
        if (objects[a_index].transform)
        {
            auto transform = find_preview_transform(objects[a_index].objectId);
            return transform.has_value() ? matrixResult::success((*transform.try_value())->world_matrix())
                                         : matrixResult::failure(*transform.try_error());
        }
        a_index = parents.empty() ? objects.size() : parents[a_index].value_or(objects.size());
    }
    return matrixResult::success(math::float4x4{});
}

std::optional<SceneInstanceHandle> EditorApplication::preview_instance() const noexcept
{
    return std::this_thread::get_id() == m_owner && !m_isStopped ? m_instance : std::nullopt;
}

Result<void> EditorApplication::check_access() const
{
    if (std::this_thread::get_id() != m_owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "Editor.owner_thread"});
    }
    if (m_isStopped || m_isMutating)
    {
        return Result<void>::failure(operation_error("Editor.operation_state"));
    }
    if (m_document && m_document->m_revision == (std::numeric_limits<std::uint64_t>::max)())
    {
        return Result<void>::failure(operation_error("Editor.revision_exhausted"));
    }
    return Result<void>::success();
}

Result<EditorApplication::PreparedPreview> EditorApplication::prepare_preview(const Scene &a_scene)
{
    auto world = m_config.createWorld ? m_config.createWorld() : World::create();
    if (!world.has_value())
    {
        return Result<PreparedPreview>::failure(*world.try_error());
    }
    auto candidate = world.take_value();
    if (!candidate)
    {
        return Result<PreparedPreview>::failure(operation_error("Editor.preview.null_world"));
    }
    auto instance = instantiate_scene(a_scene, *candidate);
    if (!instance.has_value())
    {
        return Result<PreparedPreview>::failure(*instance.try_error());
    }
    auto initialized = candidate->initialize();
    if (!initialized.has_value())
    {
        return Result<PreparedPreview>::failure(*initialized.try_error());
    }
    return Result<PreparedPreview>::success({std::move(candidate), instance.take_value()});
}

void EditorApplication::replace_preview(PreparedPreview a_preview) noexcept
{
    auto old = std::move(m_world);
    m_world = std::move(a_preview.world);
    m_instance = a_preview.instance;
    // 旧 World の Entity を参照する描画値は存在せず、Snapshot は独立した値を保持する
    if (old)
    {
        auto stopped = old->shutdown();
        (void)stopped;
    }
}

Result<void> EditorApplication::apply_scene_structure(SceneDescriptor a_descriptor, IFileSystem *a_files,
                                                      const SceneDocument::PrefabWrite *a_write, bool a_isUndo)
{
    auto scene = Scene::create(std::move(a_descriptor));
    if (!scene.has_value())
    {
        return Result<void>::failure(*scene.try_error());
    }
    auto text = serialize_document(*scene.try_value(), m_document->file());
    if (!text.has_value())
    {
        return Result<void>::failure(*text.try_error());
    }
    auto preview = prepare_preview(*scene.try_value());
    if (!preview.has_value())
    {
        return Result<void>::failure(*preview.try_error());
    }
    if (a_write)
    {
        // 検証・Preview の準備中に外部から変更されていないか、置換直前に元のバイト列で照合する
        if (!a_files)
        {
            return Result<void>::failure(operation_error("Editor.prefab.history_requires_files"));
        }
        auto path = validate_file(*a_files, a_write->file, false, true);
        if (!path.has_value())
        {
            return Result<void>::failure(*path.try_error());
        }
        // 履歴を積んだ後に参照先が変わっても、循環や欠落を含む原本は復元しない
        if (a_write->before != a_write->after)
        {
            auto candidate = Prefab::parse(a_isUndo ? a_write->before : a_write->after);
            if (!candidate.has_value())
            {
                return Result<void>::failure(*candidate.try_error());
            }
            if (candidate.try_value()->has_nested())
            {
                const auto owner = m_document->is_prefab() ? m_document->scene().descriptor().sceneId : std::string{};
                auto checked = resolve_nested_prefab(
                    *a_files, m_config.contentRoot.value_or(path.try_value()->parent()), candidate.take_value(), owner);
                if (!checked.has_value())
                {
                    return Result<void>::failure(*checked.try_error());
                }
            }
        }
        auto bytes = a_files->read_all(*path.try_value(), Scene::k_maxFileBytes);
        if (!bytes.has_value())
        {
            return Result<void>::failure(*bytes.try_error());
        }
        const auto &expected = a_isUndo ? a_write->after : a_write->before;
        const auto &replacement = a_isUndo ? a_write->before : a_write->after;
        if (!std::ranges::equal(*bytes.try_value(), std::as_bytes(std::span{expected})))
        {
            return Result<void>::failure(operation_error("Editor.document.external_change"));
        }
        auto saved = a_files->replace_file(*path.try_value(), std::as_bytes(std::span{replacement}));
        if (!saved.has_value())
        {
            return Result<void>::failure(*saved.try_error());
        }
    }
    // 原本の公開後は割り当てや再検証を行わず、準備済みの値だけを採用する
    replace_preview(preview.take_value());
    m_document->m_scene = scene.take_value();
    m_document->m_text = text.take_value();
    ++m_document->m_revision;
    return Result<void>::success();
}

Result<std::string> EditorApplication::generate_id()
{
    if (!m_config.generateId)
    {
        return Result<std::string>::failure(operation_error("Editor.id_generator_missing"));
    }
    auto id = m_config.generateId();
    if (!id.has_value())
    {
        return id;
    }
    if (!is_valid_uuid_text(*id.try_value()))
    {
        return Result<std::string>::failure({ErrorCategory::InvalidArgument, "Editor.id_generator_invalid"});
    }
    return id;
}

Result<Scene> EditorApplication::make_new_scene(std::string_view a_name)
{
    auto sceneId = generate_id();
    if (!sceneId.has_value())
    {
        return Result<Scene>::failure(*sceneId.try_error());
    }
    auto cameraId = generate_id();
    if (!cameraId.has_value())
    {
        return Result<Scene>::failure(*cameraId.try_error());
    }
    SceneDescriptor descriptor;
    descriptor.sceneId = sceneId.take_value();
    descriptor.name = a_name;
    SceneObjectDescriptor camera;
    camera.objectId = cameraId.take_value();
    camera.name = "Camera";
    camera.transform.emplace();
    camera.transform->position.z = 3;
    camera.camera.emplace();
    descriptor.objects.push_back(std::move(camera));
    return Scene::create(std::move(descriptor));
}

Result<void> EditorApplication::new_scene(std::string_view a_name)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.new_scene.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto scene = make_new_scene(a_name);
        if (!scene.has_value())
        {
            return Result<void>::failure(*scene.try_error());
        }
        auto text = scene.try_value()->serialize();
        if (!text.has_value())
        {
            return Result<void>::failure(*text.try_error());
        }
        auto document = std::make_unique<SceneDocument>(SceneDocument::ConstructionKey{}, scene.take_value(),
                                                        text.take_value(), std::nullopt, false);
        document->m_revision = m_document->m_revision + 1;
        auto preview = prepare_preview(document->scene());
        if (!preview.has_value())
        {
            return Result<void>::failure(*preview.try_error());
        }
        replace_preview(preview.take_value());
        m_document = std::move(document);
        m_gameViewCameraId.clear();
        m_prefabTrail.clear();
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.new_scene.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.new_scene.callback"});
    }
}

Result<Path> EditorApplication::validate_file(IFileSystem &a_files, const Path &a_file, bool a_isSaving, bool a_isPrefab)
{
    if (a_file.is_empty() || a_file.extension() != (a_isPrefab ? ".cueprefab" : ".cuescene"))
    {
        return Result<Path>::failure({ErrorCategory::InvalidArgument, "Editor.scene_file.extension"});
    }
    auto absolute = a_files.absolute_path(a_file);
    if (!absolute.has_value())
    {
        return absolute;
    }
    const Path path = absolute.take_value();
    if (!path.is_absolute())
    {
        return Result<Path>::failure({ErrorCategory::InvalidArgument, "Editor.scene_file.absolute"});
    }
    if (m_config.contentRoot)
    {
        const auto root = comparison_path(m_config.contentRoot->utf8());
        const auto destination = comparison_path(path.utf8());
        if (!destination.starts_with(root + '/'))
        {
            return Result<Path>::failure({ErrorCategory::InvalidArgument, "Editor.scene_file.outside_content"});
        }
    }
    // すべての親を調べ、字句上は Content 内でも Link から外へ出る経路を拒否する
    Path cursor = path;
    bool isLeaf = true;
    while (true)
    {
        auto info = a_files.stat(cursor);
        if (!info.has_value())
        {
            return Result<Path>::failure(*info.try_error());
        }
        if (*info.try_value())
        {
            const auto type = (**info.try_value()).type;
            if (type == FileType::Link || (isLeaf && type != FileType::Regular) ||
                (!isLeaf && type != FileType::Directory))
                return Result<Path>::failure({ErrorCategory::InvalidArgument, "Editor.scene_file.kind"});
        }
        else if (!isLeaf || !a_isSaving)
        {
            return Result<Path>::failure({ErrorCategory::InvalidArgument, "Editor.scene_file.missing"});
        }
        const auto parent = cursor.parent();
        if (parent.utf8() == cursor.utf8())
        {
            break;
        }
        cursor = parent;
        isLeaf = false;
    }
    return Result<Path>::success(path);
}

Result<Prefab> EditorApplication::load_prefab_source(IFileSystem &a_files, const Path &a_path, bool a_isPlacement) const
{
    auto source = Prefab::load(a_files, a_path);
    if (!source.has_value())
    {
        return source;
    }
    const std::string_view owner = a_isPlacement && m_document->is_prefab()
                                       ? std::string_view(m_document->scene().descriptor().sceneId)
                                       : std::string_view{};
    auto resolved =
        resolve_nested_prefab(a_files, m_config.contentRoot.value_or(a_path.parent()), source.take_value(), owner);
    if (!resolved.has_value() || !resolved.try_value()->has_nested())
    {
        return resolved;
    }
    return Prefab::create(resolved.try_value()->objects().descriptor());
}

Result<Prefab> EditorApplication::prepare_prefab_save(IFileSystem &a_files, const Path &a_path,
                                                      SceneDescriptor a_descriptor) const
{
    auto source = Prefab::compose(std::move(a_descriptor));
    if (!source.has_value() || !source.try_value()->has_nested())
    {
        return source;
    }
    auto before = source.try_value()->serialize();
    if (!before.has_value())
    {
        return Result<Prefab>::failure(*before.try_error());
    }
    auto resolved = resolve_nested_prefab(a_files, m_config.contentRoot.value_or(a_path.parent()), source.take_value());
    if (!resolved.has_value())
    {
        return resolved;
    }
    const auto after = resolved.try_value()->serialize();
    if (!after.has_value())
    {
        return Result<Prefab>::failure(*after.try_error());
    }
    // 親だけを保存して子の変更を暗黙に取り込むと表示と履歴が食い違う。明示的な更新後に再保存する
    if (*before.try_value() != *after.try_value())
    {
        return Result<Prefab>::failure(operation_error("Prefab.override.update_required"));
    }
    return resolved;
}

std::span<const EditorDocumentLocation> EditorApplication::prefab_trail() const noexcept
{
    return m_prefabTrail;
}

Result<void> EditorApplication::open_scene(IFileSystem &a_files, const Path &a_file,
                                           std::optional<math::floatTransform> a_previousCamera)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.open_scene.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        const bool isPrefab = a_file.extension() == ".cueprefab";
        auto path = validate_file(a_files, a_file, false, isPrefab);
        if (!path.has_value())
        {
            return Result<void>::failure(*path.try_error());
        }
        // 保存済みの値と、依存先を最新化した表示用の値を区別して外部変更の照合に使う
        std::optional<std::string> savedPrefab;
        const auto load = [&]() -> Result<Scene>
        {
            if (isPrefab)
            {
                auto prefab = Prefab::load(a_files, *path.try_value());
                if (!prefab.has_value())
                {
                    return Result<Scene>::failure(*prefab.try_error());
                }
                if (prefab.try_value()->has_nested())
                {
                    auto original = prefab.try_value()->objects().serialize();
                    if (!original.has_value())
                    {
                        return Result<Scene>::failure(*original.try_error());
                    }
                    savedPrefab = original.take_value();
                    auto resolved = resolve_nested_prefab(
                        a_files, m_config.contentRoot.value_or(path.try_value()->parent()), prefab.take_value());
                    if (!resolved.has_value())
                    {
                        return Result<Scene>::failure(*resolved.try_error());
                    }
                    return Result<Scene>::success(resolved.try_value()->objects());
                }
                return Result<Scene>::success(prefab.try_value()->objects());
            }
            return Scene::load(a_files, *path.try_value());
        };
        auto scene = load();
        if (!scene.has_value())
        {
            return Result<void>::failure(*scene.try_error());
        }
        auto text = serialize_document(*scene.try_value(), path.try_value());
        if (!text.has_value())
        {
            return Result<void>::failure(*text.try_error());
        }
        auto document = std::make_unique<SceneDocument>(SceneDocument::ConstructionKey{}, scene.take_value(),
                                                        text.take_value(), path.take_value(), true);
        if (savedPrefab)
        {
            document->m_savedText = std::move(*savedPrefab);
        }
        document->m_revision = m_document->m_revision + 1;
        // 戻り先の読み込みに失敗しても、編集中の内容と経路をまとめて保持する
        const auto destination = comparison_path(document->file()->utf8());
        const auto parent = std::ranges::find_if(m_prefabTrail, [&](const auto &a_location)
                                                 { return comparison_path(a_location.file.utf8()) == destination; });
        auto depth = static_cast<std::size_t>(parent - m_prefabTrail.begin());
        std::optional<EditorDocumentLocation> origin;
        std::string camera;
        if (parent != m_prefabTrail.end())
        {
            // 外部で削除された項目は復元しない
            const auto &source = document->scene().descriptor();
            if (find_object(source, parent->selection) < source.objects.size())
            {
                document->m_selected = parent->selection;
            }
            const auto index = find_object(source, parent->gameCameraId);
            if (index < source.objects.size() && source.objects[index].camera && source.objects[index].isActive)
            {
                camera = parent->gameCameraId;
            }
        }
        else if (isPrefab && m_document->file() && comparison_path(m_document->file()->utf8()) != destination)
        {
            origin.emplace(EditorDocumentLocation{*m_document->file(), m_document->m_selected, m_gameViewCameraId,
                                                  a_previousCamera});
            m_prefabTrail.reserve(depth + 1);
        }
        else if (!isPrefab)
        {
            depth = 0;
        }
        auto preview = prepare_preview(document->scene());
        if (!preview.has_value())
        {
            return Result<void>::failure(*preview.try_error());
        }
        replace_preview(preview.take_value());
        m_document = std::move(document);
        m_gameViewCameraId = std::move(camera);
        m_prefabTrail.resize(depth);
        if (origin)
        {
            m_prefabTrail.push_back(std::move(*origin));
        }
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.open_scene.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.open_scene.callback"});
    }
}

Result<void> EditorApplication::restore_scene(Scene a_scene, std::optional<Path> a_original, std::string a_savedText)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit || (a_original && (!a_original->is_absolute() ||
         (a_original->extension() != ".cuescene" && a_original->extension() != ".cueprefab"))) ||
        (a_original && m_config.contentRoot &&
         !comparison_path(a_original->utf8()).starts_with(comparison_path(m_config.contentRoot->utf8()) + '/')))
    {
        return Result<void>::failure(operation_error("Editor.restore_scene.invalid_document"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto text = serialize_document(a_scene, a_original ? &*a_original : nullptr);
        if (!text.has_value())
        {
            return Result<void>::failure(*text.try_error());
        }
        auto document = std::make_unique<SceneDocument>(SceneDocument::ConstructionKey{}, std::move(a_scene),
                                                        text.take_value(), std::move(a_original), false);
        document->m_savedText = std::move(a_savedText);
        document->m_revision = m_document->m_revision + 1;
        auto preview = prepare_preview(document->scene());
        if (!preview.has_value())
        {
            return Result<void>::failure(*preview.try_error());
        }
        replace_preview(preview.take_value());
        m_document = std::move(document);
        m_gameViewCameraId.clear();
        m_prefabTrail.clear();
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.restore_scene"});
    }
}

Result<void> EditorApplication::capture_initial_scene_file(IFileSystem &a_files)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (!m_document->file() || m_document->m_hasSavedBaseline || m_document->m_hasCapturedInitialTarget ||
        m_document->m_revision != 0 || m_document->m_edit || m_document->is_prefab())
    {
        return Result<void>::failure(operation_error("Editor.initial_scene_file.invalid_document"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto target = validate_file(a_files, *m_document->file(), true, false);
        if (!target.has_value())
        {
            return Result<void>::failure(*target.try_error());
        }
        auto info = a_files.stat(*target.try_value());
        if (!info.has_value())
        {
            return Result<void>::failure(*info.try_error());
        }
        if (!*info.try_value())
        {
            m_document->m_hasCapturedInitialTarget = true;
            return Result<void>::success();
        }
        // 新規 Scene の編集内容と Dirty 状態は変えず、保存先の正規化済み内容だけを照合に使う
        const auto scene = Scene::load(a_files, *target.try_value());
        if (!scene.has_value())
        {
            return Result<void>::failure(*scene.try_error());
        }
        auto text = serialize_document(*scene.try_value(), target.try_value());
        if (!text.has_value())
        {
            return Result<void>::failure(*text.try_error());
        }
        m_document->m_savedText = text.take_value();
        m_document->m_hasCapturedInitialTarget = true;
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.initial_scene_file"});
    }
}

Result<FileSaveOutcome> EditorApplication::save_scene(IFileSystem &a_files, const Path &a_file, bool a_overwriteConfirmed)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return Result<FileSaveOutcome>::failure(*access.try_error());
    }
    if (m_document->m_edit)
    {
        return Result<FileSaveOutcome>::failure(operation_error("Editor.save_scene.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        const bool isPrefab = m_document->is_prefab();
        auto path = validate_file(a_files, a_file, true, isPrefab);
        if (!path.has_value())
        {
            return Result<FileSaveOutcome>::failure(*path.try_error());
        }
        if (isPrefab && path.try_value()->utf8() != m_document->file()->utf8())
        {
            return Result<FileSaveOutcome>::failure(operation_error("Editor.prefab.save_as"));
        }
        // 復旧時や保存先指定での起動時も、照合用の内容があれば旧形式も正規化して比較する
        const bool sameFile = m_document->file() &&
            comparison_path(path.try_value()->utf8()) == comparison_path(m_document->file()->utf8());
        if (sameFile && !m_document->m_savedText.empty())
        {
            if (m_document->needs_overwrite_confirmation() && !a_overwriteConfirmed)
            {
                return Result<FileSaveOutcome>::failure(operation_error("Editor.document.external_change"));
            }
            const auto baselineMatches = [&]()
            {
                if (isPrefab)
                {
                    const auto file = Prefab::load(a_files, *path.try_value());
                    if (!file.has_value())
                    {
                        return false;
                    }
                    if (file.try_value()->objects().descriptor().prefabBasePlacementId !=
                        m_document->scene().descriptor().prefabBasePlacementId)
                    {
                        return false;
                    }
                    const auto source = file.try_value()->objects().serialize();
                    return source.has_value() && *source.try_value() == m_document->m_savedText;
                }
                const auto file = Scene::load(a_files, *path.try_value());
                if (!file.has_value())
                {
                    return false;
                }
                const auto source = file.try_value()->serialize();
                return source.has_value() && *source.try_value() == m_document->m_savedText;
            };
            if (!baselineMatches())
            {
                return Result<FileSaveOutcome>::failure(operation_error("Editor.document.external_change"));
            }
        }
        else if (!m_document->m_hasSavedBaseline && !a_overwriteConfirmed)
        {
            // 初回保存前に同名の File が作られた場合、別の Scene を無断で置換しない
            auto info = a_files.stat(*path.try_value());
            if (!info.has_value())
            {
                return Result<FileSaveOutcome>::failure(*info.try_error());
            }
            if (*info.try_value())
            {
                return Result<FileSaveOutcome>::failure(operation_error("Editor.document.external_change"));
            }
        }
        // 公開後に Allocation 失敗を起こさないよう保存基準を先に所有する
        std::string savedText = m_document->m_text;
        std::optional<Path> savedPath = path.take_value();
        auto save = [&]() -> Result<FileSaveOutcome>
        {
            if (!isPrefab)
            {
                return a_files.replace_file(*savedPath, std::as_bytes(std::span{savedText}));
            }
            const auto validation = validate_prefab_references(m_document->m_scene.descriptor());
            if (!validation.has_value())
            {
                return Result<FileSaveOutcome>::failure(*validation.try_error());
            }
            const auto prefab = prepare_prefab_save(a_files, *savedPath, m_document->m_scene.descriptor());
            if (!prefab.has_value())
            {
                return Result<FileSaveOutcome>::failure(*prefab.try_error());
            }
            const auto text = serialize_document(*prefab.try_value(), &*savedPath);
            if (!text.has_value())
            {
                return Result<FileSaveOutcome>::failure(*text.try_error());
            }
            return a_files.replace_file(*savedPath, std::as_bytes(std::span{*text.try_value()}));
        };
        auto saved = save();
        if (!saved.has_value())
        {
            return saved;
        }
        m_document->m_file.swap(savedPath);
        // File の公開成功を編集上の保存基準にする。電源断への耐久性は成功値で別途伝える
        m_document->m_savedText.swap(savedText);
        m_document->m_hasSavedBaseline = true;
        m_document->m_hasCapturedInitialTarget = false;
        return saved;
    }
    catch (const std::bad_alloc &)
    {
        return Result<FileSaveOutcome>::failure({ErrorCategory::PlatformFailure, "Editor.save_scene.allocation"});
    }
    catch (...)
    {
        return Result<FileSaveOutcome>::failure({ErrorCategory::PlatformFailure, "Editor.save_scene.callback"});
    }
}

Result<std::string> EditorApplication::add_cube()
{
    return add_mesh_object("Cube", k_cubeMeshId);
}

Result<FileSaveOutcome> EditorApplication::create_prefab(IFileSystem &a_files, const Path &a_file,
                                                         std::string_view a_objectId)
{
    using SaveResult = Result<FileSaveOutcome>;
    auto access = check_access();
    if (!access.has_value())
    {
        return SaveResult::failure(*access.try_error());
    }
    if (m_document->m_edit)
    {
        return SaveResult::failure(operation_error("Editor.prefab.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto path = validate_file(a_files, a_file, true, true);
        if (!path.has_value())
        {
            return SaveResult::failure(*path.try_error());
        }
        const auto &current = m_document->scene().descriptor();
        const auto count = current.objects.size();
        const auto root = find_object(current, a_objectId);
        if (root == count)
        {
            return SaveResult::failure({ErrorCategory::InvalidArgument, "Editor.prefab.object"});
        }
        auto id = generate_id();
        if (!id.has_value())
        {
            return SaveResult::failure(*id.try_error());
        }
        SceneDescriptor descriptor{.sceneId = *id.try_value(), .name = current.objects[root].name};
        const auto parents = m_document->scene().parents();
        for (std::size_t index = 0; index < count; ++index)
        {
            auto ancestor = index;
            while (ancestor != count && ancestor != root)
            {
                ancestor = parents.empty() ? count : parents[ancestor].value_or(count);
            }
            if (ancestor == root)
            {
                auto object = current.objects[index];
                // 選択した配置そのものは従来どおり独立させ、配下に置いた別の配置は共通部品として残す
                if (!object.prefabLink || !object.prefabLink->baseline ||
                    (current.objects[root].prefabLink &&
                     current.objects[root].prefabLink->placementId == object.prefabLink->placementId))
                {
                    object.prefabSourceId.reset();
                    object.prefabLink.reset();
                }
                if (index == root)
                {
                    object.parentObjectId.reset();
                }
                descriptor.objects.push_back(std::move(object));
            }
        }
        return publish_prefab(a_files, *path.try_value(), std::move(descriptor));
    }
    catch (const std::bad_alloc &)
    {
        return SaveResult::failure({ErrorCategory::PlatformFailure, "Editor.prefab.create.allocation"});
    }
    catch (...)
    {
        return SaveResult::failure({ErrorCategory::PlatformFailure, "Editor.prefab.create.callback"});
    }
}

Result<FileSaveOutcome> EditorApplication::publish_prefab(IFileSystem &a_files, const Path &a_path,
                                                          SceneDescriptor a_descriptor) const
{
    using SaveResult = Result<FileSaveOutcome>;
    // Prefab の Object 参照は配置先 Instance で解決する。範囲外の参照は黙って捨てない
    const auto validation = validate_prefab_references(a_descriptor);
    if (!validation.has_value())
    {
        return SaveResult::failure(*validation.try_error());
    }
    const auto prefab = prepare_prefab_save(a_files, a_path, std::move(a_descriptor));
    if (!prefab.has_value())
    {
        return SaveResult::failure(*prefab.try_error());
    }
    const auto text = serialize_document(*prefab.try_value(), &a_path);
    if (!text.has_value())
    {
        return SaveResult::failure(*text.try_error());
    }
    auto temporary = a_path.parent().join("." + prefab.try_value()->objects().descriptor().sceneId + ".prefab-tmp");
    if (!temporary.has_value())
    {
        return SaveResult::failure(*temporary.try_error());
    }
    auto saved = a_files.replace_file(*temporary.try_value(), std::as_bytes(std::span{*text.try_value()}));
    if (!saved.has_value())
    {
        return saved;
    }
    // 新規 Asset の ID で既存 Prefab を置き換えない。rename で上書きせずに公開する
    const auto published = a_files.rename(*temporary.try_value(), a_path);
    if (!published.has_value())
    {
        const auto removed = a_files.remove(*temporary.try_value());
        if (!removed.has_value())
        {
            auto error = *published.try_error();
            error.operation += " / " + removed.try_error()->operation;
            return SaveResult::failure(std::move(error));
        }
        return SaveResult::failure(*published.try_error());
    }
    return SaveResult::success({false});
}

Result<FileSaveOutcome> EditorApplication::create_prefab_variant(IFileSystem &a_files, const Path &a_source,
                                                                 const Path &a_file)
{
    using result = Result<FileSaveOutcome>;
    const auto access = check_access();
    if (!access.has_value())
    {
        return result::failure(*access.try_error());
    }
    if (m_document->m_edit)
    {
        return result::failure(operation_error("Editor.prefab.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto source = validate_file(a_files, a_source, false, true);
        if (!source.has_value())
        {
            return result::failure(*source.try_error());
        }
        auto path = validate_file(a_files, a_file, true, true);
        if (!path.has_value())
        {
            return result::failure(*path.try_error());
        }
        if (m_document->is_prefab() && m_document->is_dirty() &&
            comparison_path(m_document->file()->utf8()) == comparison_path(source.try_value()->utf8()))
        {
            return result::failure(operation_error("Prefab.variant.unsaved_base"));
        }
        // 既存の文書へ配置しないため、現在開いている原本からも派生できる
        auto base = load_prefab_source(a_files, *source.try_value(), false);
        if (!base.has_value())
        {
            return result::failure(*base.try_error());
        }
        auto id = generate_id();
        if (!id.has_value())
        {
            return result::failure(*id.try_error());
        }
        SceneDescriptor variant{.sceneId = id.take_value(), .name = path.try_value()->stem()};
        const auto added = append_prefab(variant, *base.try_value(), nullptr);
        if (!added.has_value())
        {
            return result::failure(*added.try_error());
        }
        return publish_prefab(a_files, *path.try_value(), std::move(variant));
    }
    catch (const std::bad_alloc &)
    {
        return result::failure({ErrorCategory::PlatformFailure, "Editor.prefab.variant.allocation"});
    }
    catch (...)
    {
        return result::failure({ErrorCategory::PlatformFailure, "Editor.prefab.variant.callback"});
    }
}

Result<void> EditorApplication::append_prefab(SceneDescriptor &a_target, const Prefab &a_prefab,
                                              SceneDocument::Command *a_command)
{
    const auto &prefabDescriptor = a_prefab.objects().descriptor();
    const auto &objects = prefabDescriptor.objects;
    auto revision = a_prefab.capture_revision();
    if (!revision.has_value())
    {
        return Result<void>::failure(*revision.try_error());
    }
    // 再読込後も編集箇所と原本の変更を区別できるよう、ID を置き換える前の定義を共有する
    const auto baseline = revision.take_value();
    // 同時に配置した複数ルートも同じ配置に属する。既存の配置 ID を再利用しない
    const auto placement = generate_id();
    if (!placement.has_value())
    {
        return Result<void>::failure(*placement.try_error());
    }
    const auto &placementId = *placement.try_value();
    if (std::ranges::any_of(a_target.objects, [&](const auto &a_object)
                            { return a_object.prefabLink && a_object.prefabLink->placementId == placementId; }))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.prefab.duplicate_placement"});
    }
    std::pmr::unordered_map<std::string_view, std::string> ids(cpu_memory_resource(CpuMemoryUse::Editor));
    ids.reserve(objects.size());
    for (const auto &object : objects)
    {
        auto id = generate_id();
        if (!id.has_value())
        {
            return Result<void>::failure(*id.try_error());
        }
        ids.emplace(object.objectId, id.take_value());
    }
    if (a_command)
    {
        a_command->structuralObjects.reserve(objects.size());
    }
    else
    {
        a_target.prefabBasePlacementId = placementId;
    }
    for (const auto &source : objects)
    {
        auto object = source;
        object.objectId = ids.at(source.objectId);
        auto &link = object.prefabLink.emplace();
        link.placementId = placementId;
        link.baseline = baseline;
        link.prefabId = prefabDescriptor.sceneId;
        link.sourceObjectId = source.objectId;
        link.components = prefab_component_kinds(source);
        link.scripts.reserve(source.scripts.size());
        if (object.camera && object.camera->rail)
        {
            // 同じ Prefab を複数置いたとき、各 Camera は自分の組の経路と注視点だけを参照する
            auto &rail = *object.camera->rail;
            if (!ids.contains(rail.splineId) || (!rail.lookAtId.empty() && !ids.contains(rail.lookAtId)))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.prefab.external_reference"});
            }
            rail.splineId = ids.at(rail.splineId);
            if (!rail.lookAtId.empty())
            {
                rail.lookAtId = ids.at(rail.lookAtId);
            }
        }
        if (object.parentObjectId)
        {
            object.parentObjectId = ids.at(*source.parentObjectId);
        }
        else
        {
            // 配置単位のルートに参照を残し、編集する姿勢は Scene の Object に保持する
            object.prefabSourceId = prefabDescriptor.sceneId;
            if (a_command && a_command->selectedAfter.empty())
            {
                a_command->selectedAfter = object.objectId;
            }
            if (a_command)
            {
                // 派生型は名前も継承し、通常配置の場合だけ Hierarchy の重複を避ける
                object.name = unique_object_name(a_target.objects, object.name);
            }
        }
        for (auto &script : object.scripts)
        {
            auto id = generate_id();
            if (!id.has_value())
            {
                return Result<void>::failure(*id.try_error());
            }
            // 入れ替えや同型 Script の追加で、元の割り当てを取り違えないよう発行前後の ID を対にする
            link.scripts.push_back({script.instanceId, *id.try_value()});
            script.instanceId = id.take_value();
            for (auto &property : script.properties)
            {
                if (property.kind != ScriptPropertyKind::Object || property.text.empty())
                {
                    continue;
                }
                const auto target = ids.find(property.text);
                if (target == ids.end())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.prefab.external_reference"});
                }
                property.text = target->second;
            }
        }
        if (a_command)
        {
            a_command->structuralObjects.emplace_back(a_target.objects.size(), object);
        }
        a_target.objects.push_back(std::move(object));
    }
    return Result<void>::success();
}

Result<void> EditorApplication::place_prefab(IFileSystem &a_files, const Path &a_file)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.prefab.editing"));
    }

    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto path = validate_file(a_files, a_file, false, true);
        if (!path.has_value())
        {
            return Result<void>::failure(*path.try_error());
        }
        const auto prefab = load_prefab_source(a_files, *path.try_value());
        if (!prefab.has_value())
        {
            return Result<void>::failure(*prefab.try_error());
        }
        auto descriptor = m_document->scene().descriptor();
        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::AddObjects;
        command.formatBefore = descriptor.formatVersion;
        command.selectedBefore = m_document->m_selected;
        auto added = append_prefab(descriptor, *prefab.try_value(), &command);
        if (!added.has_value())
        {
            return added;
        }
        return apply_added_objects(std::move(descriptor), std::move(command));
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.prefab.place.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.prefab.place.callback"});
    }
}

Result<std::string> EditorApplication::add_mesh_object(std::string_view a_name, std::string_view a_meshId,
                                                       std::string_view a_materialId)
{
    return add_named_object(a_name, a_meshId, a_materialId, nullptr, {});
}

/// @brief Mesh や Material を要求せず、保存済みの入力値と同じ制約で UI を作る
Result<std::string> EditorApplication::add_game_ui(std::string_view a_name, const GameUiElement &a_element,
                                                  std::string_view a_parent)
{
    return add_named_object(a_name, {}, {}, &a_element, a_parent);
}

/// @brief 編集を仮 Scene で検証してから Preview と履歴へ同時に公開する
Result<std::string> EditorApplication::add_named_object(std::string_view a_name, std::string_view a_meshId,
                                                       std::string_view a_materialId, const GameUiElement *a_ui,
                                                       std::string_view a_parent)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return Result<std::string>::failure(*access.try_error());
    }
    if (m_document->m_edit)
    {
        return Result<std::string>::failure(operation_error("Editor.add_mesh_object.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto id = generate_id();
        if (!id.has_value())
        {
            return id;
        }
        auto descriptor = m_document->m_scene.descriptor();
        if (find_object(descriptor, *id.try_value()) != descriptor.objects.size())
        {
            return Result<std::string>::failure({ErrorCategory::InvalidArgument, "Editor.add_mesh_object.duplicate_id"});
        }
        SceneObjectDescriptor object;
        object.objectId = *id.try_value();
        object.name = a_name;
        // 連番付きの候補が使用済みでも、次の候補は常に元の名前から組み立てる
        for (std::size_t suffix = 1; std::any_of(descriptor.objects.begin(), descriptor.objects.end(),
                                                 [&](const auto &a_object) { return a_object.name == object.name; });
             ++suffix)
            object.name = std::string(a_name) + '(' + std::to_string(suffix) + ')';
        object.transform.emplace();
        if (a_ui)
        {
            object.gameUi = *a_ui;
            if (!a_parent.empty())
            {
                object.parentObjectId = std::string(a_parent);
            }
        }
        else
        {
            object.mesh.emplace(SceneMeshDescriptor{std::string(a_meshId)});
        }
        if (!a_materialId.empty())
        {
            object.material.emplace(SceneMaterialDescriptor{std::string(a_materialId)});
        }
        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::AddObject;
        command.object = object;
        command.objectIndex = descriptor.objects.size();
        command.formatBefore = descriptor.formatVersion;
        command.selectedBefore = m_document->m_selected;
        command.selectedAfter = object.objectId;
        std::string selected = object.objectId;
        descriptor.objects.push_back(std::move(object));
        auto applied = apply_scene_structure(std::move(descriptor));
        if (!applied.has_value())
        {
            return Result<std::string>::failure(*applied.try_error());
        }
        command.formatAfter = m_document->m_scene.descriptor().formatVersion;
        m_document->m_selected.swap(selected);
        command.secondaryBefore.swap(m_document->m_secondary);
        m_document->append_command(std::move(command));
        return id;
    }
    catch (const std::bad_alloc &)
    {
        return Result<std::string>::failure({ErrorCategory::PlatformFailure, "Editor.add_mesh_object.allocation"});
    }
    catch (...)
    {
        return Result<std::string>::failure({ErrorCategory::PlatformFailure, "Editor.add_mesh_object.callback"});
    }
}

Result<bool> EditorApplication::place_mesh_group(std::string_view a_name, std::span<const EditorMeshGroupPart> a_parts)
{
    try
    {
        std::vector<EditorMeshGroupNode> nodes;
        nodes.reserve(a_parts.size());
        for (const auto &part : a_parts)
        {
            nodes.push_back({part.name, {}, {}, {SceneMeshDescriptor{std::string(part.meshId)}}});
        }
        return place_mesh_nodes(a_name, nodes);
    }
    catch (const std::bad_alloc &)
    {
        return Result<bool>::failure({ErrorCategory::PlatformFailure, "Editor.mesh_group.allocation"});
    }
}

Result<bool> EditorApplication::place_mesh_nodes(std::string_view a_name, std::span<const EditorMeshGroupNode> a_nodes)
{
    using R = Result<bool>;
    const auto access = check_access();
    if (!access.has_value())
    {
        return R::failure(*access.try_error());
    }
    if (m_document->m_edit || m_document->is_prefab())
    {
        return R::failure(operation_error("Editor.mesh_group.unavailable"));
    }

    const ScopedFlag mutation(m_isMutating);
    try
    {
        const auto &current = m_document->scene().descriptor();
        if (a_nodes.empty())
        {
            return R::failure({ErrorCategory::InvalidArgument, "Editor.mesh_group.empty"});
        }

        // 再取り込み時も既存のグループや手動配置を残し、同じ Mesh を自動で重ねない
        std::unordered_set<std::string_view> placedMeshes;
        placedMeshes.reserve(current.objects.size());
        for (const auto &object : current.objects)
        {
            if (object.mesh)
            {
                placedMeshes.emplace(object.mesh->assetId);
            }
        }
        for (std::size_t index = 0; index < a_nodes.size(); ++index)
        {
            const auto &node = a_nodes[index];
            if (node.parentIndex && *node.parentIndex >= index)
            {
                return R::failure({ErrorCategory::InvalidArgument, "Editor.mesh_group.parent"});
            }
            if (std::ranges::any_of(node.meshes, [&](const SceneMeshDescriptor &a_mesh)
                                    { return placedMeshes.contains(a_mesh.assetId); }))
            {
                return R::success(false);
            }
        }

        auto rootId = generate_id();
        if (!rootId.has_value())
        {
            return R::failure(*rootId.try_error());
        }
        SceneObjectDescriptor root;
        root.objectId = rootId.take_value();
        root.name = unique_object_name(current.objects, a_name);
        root.transform.emplace();

        // 生成した全 Node を一回の編集にまとめ、World の構築が通ってから公開する
        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::AddObjects;
        command.formatBefore = current.formatVersion;
        command.selectedBefore = m_document->m_selected;
        command.selectedAfter = root.objectId;
        command.structuralObjects.reserve(a_nodes.size() + 1);
        auto descriptor = current;
        descriptor.objects.reserve(current.objects.size() + a_nodes.size() + 1);
        command.structuralObjects.emplace_back(descriptor.objects.size(), root);
        descriptor.objects.push_back(std::move(root));
        std::vector<std::string> nodeIds;
        nodeIds.reserve(a_nodes.size());
        for (const auto &node : a_nodes)
        {
            auto id = generate_id();
            if (!id.has_value())
            {
                return R::failure(*id.try_error());
            }
            SceneObjectDescriptor object;
            object.objectId = id.take_value();
            nodeIds.push_back(object.objectId);
            object.name = node.name;
            object.parentObjectId = node.parentIndex ? nodeIds[*node.parentIndex] : command.selectedAfter;
            object.transform = node.localTransform;
            if (!node.meshes.empty())
            {
                object.mesh = node.meshes.front();
            }
            command.structuralObjects.emplace_back(descriptor.objects.size(), object);
            descriptor.objects.push_back(std::move(object));

            // Page をまたぐ部分は単位 Transform の子として、編集 Node と同じ姿勢を共有する
            for (std::size_t meshIndex = 1; meshIndex < node.meshes.size(); ++meshIndex)
            {
                auto meshId = generate_id();
                if (!meshId.has_value())
                {
                    return R::failure(*meshId.try_error());
                }
                SceneObjectDescriptor child;
                child.objectId = meshId.take_value();
                child.name = "Mesh Part " + std::to_string(meshIndex + 1);
                child.parentObjectId = nodeIds.back();
                child.transform.emplace();
                child.mesh = node.meshes[meshIndex];
                command.structuralObjects.emplace_back(descriptor.objects.size(), child);
                descriptor.objects.push_back(std::move(child));
            }
        }

        auto applied = apply_added_objects(std::move(descriptor), std::move(command));
        if (!applied.has_value())
        {
            return R::failure(*applied.try_error());
        }
        return R::success(true);
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "Editor.mesh_group.allocation"});
    }
    catch (...)
    {
        return R::failure({ErrorCategory::PlatformFailure, "Editor.mesh_group.callback"});
    }
}

Result<void> EditorApplication::apply_added_objects(SceneDescriptor a_descriptor, SceneDocument::Command a_command,
                                                   IFileSystem *a_files)
{
    std::string selected = a_command.selectedAfter;
    auto applied = apply_scene_structure(std::move(a_descriptor), a_files,
                                         a_command.prefabWrite ? &*a_command.prefabWrite : nullptr);
    if (!applied.has_value())
    {
        return applied;
    }
    a_command.formatAfter = m_document->scene().descriptor().formatVersion;
    m_document->m_selected.swap(selected);
    a_command.secondaryBefore.swap(m_document->m_secondary);
    m_document->append_command(std::move(a_command));
    return Result<void>::success();
}

namespace
{
/// @brief 同じ ID の更新だけを他の Object に反映する。解除と別 ID への付け替えは単体操作
void update_shared_controller(SceneDescriptor &a_scene, const SceneObjectDescriptor &a_before,
                              const SceneObjectDescriptor &a_after)
{
    if (!a_before.mesh || !a_after.mesh || !a_before.mesh->controller || !a_after.mesh->controller ||
        a_before.mesh->controller == a_after.mesh->controller ||
        a_before.mesh->controller->id != a_after.mesh->controller->id)
    {
        return;
    }
    const auto replacement = a_after.mesh->controller;
    for (auto &object : a_scene.objects)
    {
        if (object.mesh && object.mesh->controller && object.mesh->controller->id == replacement->id)
        {
            object.mesh->controller = replacement;
        }
    }
}
} // namespace

Result<void> EditorApplication::apply_object_edit(SceneDescriptor a_descriptor, std::size_t a_index)
{
    SceneDocument::Command command;
    command.kind = SceneDocument::CommandKind::EditObject;
    command.object = m_document->m_scene.descriptor().objects[a_index];
    command.objectAfter = a_descriptor.objects[a_index];
    update_shared_controller(a_descriptor, command.object, command.objectAfter);
    command.formatBefore = a_descriptor.formatVersion;
    command.selectedBefore = m_document->m_selected;
    command.selectedAfter = m_document->m_selected;
    auto applied = apply_scene_structure(std::move(a_descriptor));
    if (!applied.has_value())
    {
        return applied;
    }
    command.formatAfter = m_document->m_scene.descriptor().formatVersion;
    m_document->append_command(std::move(command));
    return Result<void>::success();
}

Result<void> EditorApplication::rename_object(std::string_view a_objectId, std::string_view a_name)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.rename_object.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.rename_object.id"});
        }
        auto &object = descriptor.objects[index];
        if (object.name == a_name)
        {
            return Result<void>::success();
        }
        auto name = unique_object_name(descriptor.objects, a_name, &object);
        if (object.name == name)
        {
            return Result<void>::success();
        }
        object.name = std::move(name);
        return apply_object_edit(std::move(descriptor), index);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.rename_object.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.rename_object.callback"});
    }
}

Result<void> EditorApplication::reparent_object(std::string_view a_objectId, std::string_view a_parentId)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.reparent_object.editing"));
    }
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto count = descriptor.objects.size();
        const auto index = find_object(descriptor, a_objectId);
        const auto parent = a_parentId.empty() ? count : find_object(descriptor, a_parentId);
        if (index == count || (!a_parentId.empty() && parent == count))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.reparent_object.id"});
        }
        const auto parents = m_document->m_scene.parents();
        if ((parents.empty() ? count : parents[index].value_or(count)) == parent)
        {
            return Result<void>::success();
        }
        for (auto ancestor = parent; ancestor != count;
             ancestor = parents.empty() ? count : parents[ancestor].value_or(count))
        {
            if (ancestor == index)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.reparent_object.cycle"});
            }
        }

        const auto oldWorld = preview_world_matrix(index);
        if (!oldWorld.has_value())
        {
            return Result<void>::failure(*oldWorld.try_error());
        }
        const auto parentWorld = preview_world_matrix(parent);
        if (!parentWorld.has_value())
        {
            return Result<void>::failure(*parentWorld.try_error());
        }
        auto local = math::rebase_transform(*oldWorld.try_value(), *parentWorld.try_value());
        if (!local.has_value())
        {
            return Result<void>::failure(*local.try_error());
        }
        auto &object = descriptor.objects[index];
        object.transform = local.take_value();
        object.parentObjectId = parent == count ? std::nullopt : std::optional{descriptor.objects[parent].objectId};
        const ScopedFlag mutation(m_isMutating);
        return apply_object_edit(std::move(descriptor), index);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.reparent_object.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.reparent_object.callback"});
    }
}

Result<void> EditorApplication::delete_object(std::string_view a_objectId, bool a_includeSelection)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.delete_object.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size() || (a_includeSelection && a_objectId != m_document->m_selected))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.delete_object.id"});
        }

        // 元の並びと子孫の定義を一度に復元できるよう、削除する行をまとめて記録する
        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::DeleteObject;
        command.selectedBefore = m_document->m_selected;
        command.selectedAfter = command.selectedBefore;
        const auto count = descriptor.objects.size();
        const auto deleted = subtree_mask(m_document->m_scene, index, a_includeSelection ? m_document.get() : nullptr);
        std::vector<SceneObjectDescriptor> remaining;
        remaining.reserve(count);
        for (std::size_t member = 0; member < count; ++member)
        {
            auto &removed = descriptor.objects[member];
            if (deleted[member])
            {
                if (removed.objectId == command.selectedAfter)
                {
                    command.selectedAfter.clear();
                }
                command.structuralObjects.emplace_back(member, std::move(removed));
            }
            else
            {
                if (removed.objectId != m_document->m_selected && m_document->is_selected(removed.objectId))
                {
                    command.secondaryAfter.push_back(removed.objectId);
                }
                remaining.push_back(std::move(removed));
            }
        }
        descriptor.objects = std::move(remaining);
        std::ranges::sort(command.secondaryAfter);
        if (command.selectedAfter.empty() && !command.secondaryAfter.empty())
        {
            command.selectedAfter = std::move(command.secondaryAfter.back());
            command.secondaryAfter.pop_back();
        }
        // Preview の公開後は割り当て失敗が起きないよう、履歴と正本の選択を先に準備する
        auto selected = command.selectedAfter;
        auto secondary = command.secondaryAfter;

        auto applied = apply_scene_structure(std::move(descriptor));
        if (!applied.has_value())
        {
            return applied;
        }
        m_document->m_selected.swap(selected);
        command.secondaryBefore.swap(m_document->m_secondary);
        m_document->m_secondary.swap(secondary);
        m_document->append_command(std::move(command));
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.delete_object.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.delete_object.callback"});
    }
}

Result<void> EditorApplication::select_object(std::string_view a_objectId, EditorSelectionMode a_mode)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.select_object.editing"));
    }
    const auto &descriptor = m_document->m_scene.descriptor();
    const auto index = find_object(descriptor, a_objectId);
    if (index == descriptor.objects.size() && (!a_objectId.empty() || a_mode != EditorSelectionMode::Replace))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.select_object.id"});
    }
    try
    {
        std::string primary(a_objectId);
        std::vector<std::string> secondary;
        if (a_mode == EditorSelectionMode::Toggle)
        {
            // Ctrl で追加した Object を主選択とし、解除時は残る Object を一つ昇格する
            secondary = m_document->m_secondary;
            const auto found = std::lower_bound(secondary.begin(), secondary.end(), a_objectId);
            if (a_objectId == m_document->m_selected)
            {
                primary.clear();
                if (!secondary.empty())
                {
                    primary = std::move(secondary.back());
                    secondary.pop_back();
                }
            }
            else if (found != secondary.end() && *found == a_objectId)
            {
                primary = m_document->m_selected;
                secondary.erase(found);
            }
            else if (!m_document->m_selected.empty())
            {
                const auto insert = std::lower_bound(secondary.begin(), secondary.end(), m_document->m_selected);
                secondary.insert(insert, m_document->m_selected);
            }
        }
        else if (a_mode == EditorSelectionMode::Subtree || a_mode == EditorSelectionMode::AddSubtree)
        {
            const auto descendants = subtree_mask(m_document->m_scene, index, nullptr);
            for (std::size_t child = 0; child < descriptor.objects.size(); ++child)
            {
                const auto &id = descriptor.objects[child].objectId;
                if (child != index && (descendants[child] ||
                    (a_mode == EditorSelectionMode::AddSubtree && m_document->is_selected(id))))
                {
                    secondary.push_back(id);
                }
            }
            std::ranges::sort(secondary);
        }
        else if (a_mode != EditorSelectionMode::Replace)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.select_object.mode"});
        }
        m_document->m_selected.swap(primary);
        m_document->m_secondary.swap(secondary);
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.select_object.allocation"});
    }
}

Result<void> EditorApplication::apply_preview_transform(std::string_view a_id, const math::floatTransform &a_value)
{
    if (!m_world || !m_instance)
    {
        return Result<void>::failure(operation_error("Editor.preview.missing"));
    }
    auto entity = m_world->find_by_id(*m_instance, a_id);
    if (!entity.has_value())
    {
        return Result<void>::failure(*entity.try_error());
    }
    auto component = m_world->get_component<TransformComponent>(*entity.try_value());
    if (!component.has_value())
    {
        return Result<void>::failure(*component.try_error());
    }
    auto changed = (*component.try_value())->set_local(a_value);
    if (!changed.has_value())
    {
        return changed;
    }
    auto synchronized = m_world->update(std::chrono::nanoseconds{0});
    if (!synchronized.has_value())
    {
        // Preview は派生値なので、異常失敗した World は編集正本から復元する
        auto recovery = prepare_preview(m_document->m_scene);
        if (recovery.has_value())
        {
            replace_preview(recovery.take_value());
        }
        return synchronized;
    }
    return Result<void>::success();
}

Result<void> EditorApplication::change_transform(std::string_view a_id, const math::floatTransform &a_value)
{
    auto descriptor = m_document->m_scene.descriptor();
    const auto index = find_object(descriptor, a_id);
    if (index == descriptor.objects.size() || !descriptor.objects[index].transform)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.transform.object"});
    }
    if (same_transform(*descriptor.objects[index].transform, a_value))
    {
        return Result<void>::success();
    }
    descriptor.objects[index].transform = a_value;
    auto scene = Scene::create(std::move(descriptor));
    if (!scene.has_value())
    {
        return Result<void>::failure(*scene.try_error());
    }
    auto text = serialize_document(*scene.try_value(), m_document->file());
    if (!text.has_value())
    {
        return Result<void>::failure(*text.try_error());
    }
    auto applied = apply_preview_transform(a_id, a_value);
    if (!applied.has_value())
    {
        return applied;
    }
    m_document->m_scene = scene.take_value();
    m_document->m_text = text.take_value();
    ++m_document->m_revision;
    return Result<void>::success();
}

Result<void> EditorApplication::set_transform(std::string_view a_objectId, const math::floatTransform &a_transform)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.set_transform.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        const auto &descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size() || !descriptor.objects[index].transform)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.transform.object"});
        }
        const auto before = *descriptor.objects[index].transform;
        if (same_transform(before, a_transform))
        {
            return Result<void>::success();
        }
        SceneDocument::Command command;
        command.object.objectId = a_objectId;
        command.before = before;
        command.after = a_transform;
        command.selectedBefore = m_document->m_selected;
        command.selectedAfter = m_document->m_selected;
        auto changed = change_transform(a_objectId, a_transform);
        if (!changed.has_value())
        {
            return changed;
        }
        m_document->append_command(std::move(command));
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.transform.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.transform.callback"});
    }
}

Result<void> EditorApplication::add_component(std::string_view a_objectId, EditorComponentKind a_kind)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.add_component.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.add_component.object"});
        }
        auto &object = descriptor.objects[index];
        const auto duplicate = []
        { return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.add_component.duplicate"}); };
        switch (a_kind)
        {
        case EditorComponentKind::Mesh:
            if (object.mesh)
            {
                return duplicate();
            }
            object.mesh.emplace();
            break;
        case EditorComponentKind::Camera:
            if (object.camera)
            {
                return duplicate();
            }
            object.camera.emplace();
            break;
        case EditorComponentKind::Collider:
            if (object.collider)
            {
                return duplicate();
            }
            object.collider.emplace();
            break;
        case EditorComponentKind::RigidBody:
            if (!object.collider)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.add_component.collider_required"});
            }
            if (object.rigidBody)
            {
                return duplicate();
            }
            object.rigidBody.emplace();
            if (object.collider->shape == SceneColliderShape::Mesh)
            {
                object.rigidBody->motion = SceneRigidBodyMotion::Static;
            }
            break;
        case EditorComponentKind::PointLight:
            if (object.pointLight)
            {
                return duplicate();
            }
            object.pointLight.emplace();
            break;
        case EditorComponentKind::DirectionalLight:
            if (object.directionalLight)
            {
                return duplicate();
            }
            object.directionalLight.emplace();
            break;
        case EditorComponentKind::SpotLight:
            if (object.spotLight)
            {
                return duplicate();
            }
            object.spotLight.emplace();
            break;
        case EditorComponentKind::AudioSource:
            if (object.audioSource)
            {
                return duplicate();
            }
            object.audioSource.emplace();
            break;
        case EditorComponentKind::Effect:
            if (object.effect)
            {
                return duplicate();
            }
            object.effect.emplace();
            break;
        case EditorComponentKind::LineRenderer:
            if (object.line)
            {
                return duplicate();
            }
            object.line.emplace();
            break;
        case EditorComponentKind::Navigation:
            if (object.navigation)
            {
                return duplicate();
            }
            object.navigation.emplace();
            break;
        case EditorComponentKind::Spline:
            if (object.spline)
            {
                return duplicate();
            }
            object.spline = default_editor_spline();
            break;
        case EditorComponentKind::GameUi:
            if (object.gameUi)
            {
                return duplicate();
            }
            object.gameUi.emplace();
            object.gameUi->text = object.name;
            break;
        default:
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.add_component.kind"});
        }

        return apply_object_edit(std::move(descriptor), index);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.add_component.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.add_component.callback"});
    }
}

Result<void> EditorApplication::remove_component(std::string_view a_objectId, EditorComponentKind a_kind)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.remove_component.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.remove_component.object"});
        }
        auto &object = descriptor.objects[index];
        const auto missing = []
        { return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.remove_component.missing"}); };
        switch (a_kind)
        {
        case EditorComponentKind::Mesh:
            if (!object.mesh)
            {
                return missing();
            }
            object.mesh.reset();
            // Material は Mesh と一緒に外し、Undo でも一度に復元する
            object.material.reset();
            object.materialSlotOverrides.clear();
            break;
        case EditorComponentKind::Camera:
            if (!object.camera)
            {
                return missing();
            }
            object.camera.reset();
            break;
        case EditorComponentKind::Collider:
            if (!object.collider)
            {
                return missing();
            }
            object.collider.reset();
            // Collider なしの剛体を保存せず、Undo では形状と剛体を一度に復元する
            object.rigidBody.reset();
            break;
        case EditorComponentKind::PointLight:
            if (!object.pointLight)
            {
                return missing();
            }
            object.pointLight.reset();
            break;
        case EditorComponentKind::DirectionalLight:
            if (!object.directionalLight)
            {
                return missing();
            }
            object.directionalLight.reset();
            break;
        case EditorComponentKind::SpotLight:
            if (!object.spotLight)
            {
                return missing();
            }
            object.spotLight.reset();
            break;
        case EditorComponentKind::AudioSource:
            if (!object.audioSource)
            {
                return missing();
            }
            object.audioSource.reset();
            break;
        case EditorComponentKind::Effect:
            if (!object.effect)
            {
                return missing();
            }
            object.effect.reset();
            break;
        case EditorComponentKind::LineRenderer:
            if (!object.line)
            {
                return missing();
            }
            object.line.reset();
            break;
        case EditorComponentKind::Navigation:
            if (!object.navigation)
            {
                return missing();
            }
            object.navigation.reset();
            break;
        case EditorComponentKind::Spline:
            if (!object.spline)
            {
                return missing();
            }
            object.spline.reset();
            break;
        case EditorComponentKind::GameUi:
            if (!object.gameUi)
            {
                return missing();
            }
            object.gameUi.reset();
            break;
        case EditorComponentKind::RigidBody:
            if (!object.rigidBody)
            {
                return missing();
            }
            object.rigidBody.reset();
            break;
        default:
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.remove_component.kind"});
        }
        return apply_object_edit(std::move(descriptor), index);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.remove_component.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.remove_component.callback"});
    }
}

Result<void> EditorApplication::set_animation_controller(std::string_view a_objectId,
                                                        std::shared_ptr<const AnimationController> a_controller)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    try
    {
        const auto &scene = m_document->m_scene.descriptor();
        const auto index = find_object(scene, a_objectId);
        if (index == scene.objects.size() || !scene.objects[index].mesh)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.controller.mesh"});
        }
        auto mesh = *scene.objects[index].mesh;
        if (a_controller && a_controller->id.empty())
        {
            auto id = generate_id();
            if (!id.has_value())
            {
                return Result<void>::failure(*id.try_error());
            }
            auto owned = std::make_shared<AnimationController>(*a_controller);
            owned->id = id.take_value();
            a_controller = std::move(owned);
        }
        mesh.controller = std::move(a_controller);
        if (mesh.controller)
        {
            mesh.locomotion.reset();
        }
        return set_component_values(a_objectId, mesh);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.controller.allocation"});
    }
}

Result<void> EditorApplication::set_component_values(std::string_view a_objectId,
                                                     const editorComponentValues &a_values)
{
    if (const auto *transform = std::get_if<math::floatTransform>(&a_values))
    {
        return set_transform(a_objectId, *transform);
    }
    if (const auto *material = std::get_if<SceneMaterialDescriptor>(&a_values))
    {
        return set_material(a_objectId, material->assetId, material->isDecal);
    }
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.component_values.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.component_values.object"});
        }
        auto &object = descriptor.objects[index];
        if (const auto *mesh = std::get_if<SceneMeshDescriptor>(&a_values); mesh && object.mesh)
        {
            const bool isGeometryChanged = object.mesh->assetId != mesh->assetId ||
                                           object.mesh->modelMeshIndex != mesh->modelMeshIndex;
            if (!isGeometryChanged && object.mesh->animation == mesh->animation &&
                object.mesh->locomotion == mesh->locomotion && object.mesh->controller == mesh->controller &&
                object.mesh->animationMarkers == mesh->animationMarkers)
            {
                return Result<void>::success();
            }
            object.mesh = *mesh;
            // Slot の ID はモデルに属するため、別モデルへ切り替えるときは旧割り当てを除く
            if (isGeometryChanged)
            {
                object.materialSlotOverrides.clear();
            }
        }
        else if (const auto *camera = std::get_if<SceneCameraDescriptor>(&a_values); camera && object.camera)
        {
            if (*camera == *object.camera)
            {
                return Result<void>::success();
            }
            object.camera = *camera;
        }
        else if (const auto *collider = std::get_if<SceneColliderDescriptor>(&a_values); collider && object.collider)
        {
            if (*object.collider == *collider)
            {
                return Result<void>::success();
            }
            object.collider = *collider;
        }
        else if (const auto *rigidBody = std::get_if<SceneRigidBodyDescriptor>(&a_values); rigidBody && object.rigidBody)
        {
            if (*object.rigidBody == *rigidBody)
            {
                return Result<void>::success();
            }
            object.rigidBody = *rigidBody;
        }
        else if (const auto *light = std::get_if<ScenePointLightDescriptor>(&a_values); light && object.pointLight)
        {
            if (*object.pointLight == *light)
            {
                return Result<void>::success();
            }
            object.pointLight = *light;
            return apply_object_edit(std::move(descriptor), index);
        }
        else if (const auto *light = std::get_if<SceneDirectionalLightDescriptor>(&a_values);
                 light && object.directionalLight)
        {
            if (*object.directionalLight == *light)
            {
                return Result<void>::success();
            }
            object.directionalLight = *light;
            return apply_object_edit(std::move(descriptor), index);
        }
        else if (const auto *light = std::get_if<SceneSpotLightDescriptor>(&a_values); light && object.spotLight)
        {
            if (*object.spotLight == *light)
            {
                return Result<void>::success();
            }
            object.spotLight = *light;
            return apply_object_edit(std::move(descriptor), index);
        }
        else if (const auto *audio = std::get_if<SceneAudioSourceDescriptor>(&a_values); audio && object.audioSource)
        {
            if (*object.audioSource == *audio)
            {
                return Result<void>::success();
            }
            object.audioSource = *audio;
        }
        else if (const auto *effect = std::get_if<SceneEffectDescriptor>(&a_values); effect && object.effect)
        {
            if (*object.effect == *effect)
            {
                return Result<void>::success();
            }
            object.effect = *effect;
        }
        else if (const auto *line = std::get_if<RenderLine>(&a_values); line && object.line)
        {
            if (*object.line == *line)
            {
                return Result<void>::success();
            }
            object.line = *line;
        }
        else if (const auto *nav = std::get_if<NavigationSettings>(&a_values); nav && object.navigation)
        {
            if (*object.navigation == *nav)
            {
                return Result<void>::success();
            }
            object.navigation = *nav;
        }
        else if (const auto *path = std::get_if<SceneSplineDescriptor>(&a_values); path && object.spline)
        {
            if (*object.spline == *path)
            {
                return Result<void>::success();
            }
            object.spline = *path;
        }
        else if (const auto *ui = std::get_if<GameUiElement>(&a_values); ui && object.gameUi)
        {
            if (*object.gameUi == *ui)
            {
                return Result<void>::success();
            }
            object.gameUi = *ui;
        }
        else
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.component_values.missing"});
        }
        return apply_object_edit(std::move(descriptor), index);
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.component_values.callback"});
    }
}

Result<void> EditorApplication::set_navigation_bake(std::string_view a_bake)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit || m_document->is_prefab())
    {
        return Result<void>::failure(operation_error("Editor.navigation_bake.unavailable"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->scene().descriptor();
        if (descriptor.navigationBake == a_bake)
        {
            return Result<void>::success();
        }
        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::NavigationBake;
        command.bakeBefore = descriptor.navigationBake;
        command.bakeAfter = a_bake;
        command.formatBefore = descriptor.formatVersion;
        command.selectedBefore = command.selectedAfter = m_document->m_selected;
        descriptor.navigationBake = a_bake;
        auto applied = apply_scene_structure(std::move(descriptor));
        if (!applied.has_value())
        {
            return applied;
        }
        command.formatAfter = m_document->m_scene.descriptor().formatVersion;
        m_document->append_command(std::move(command));
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.navigation_bake.callback"});
    }
}

Result<void> EditorApplication::set_audio_mixer(const AudioMixerSettings &a_mixer)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit || m_document->is_prefab() || !a_mixer.valid())
    {
        return Result<void>::failure(operation_error("Editor.audio_mixer.unavailable"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->scene().descriptor();
        if (descriptor.audioMixer == a_mixer)
        {
            return Result<void>::success();
        }
        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::AudioMixer;
        command.mixerBefore = descriptor.audioMixer;
        command.mixerAfter = a_mixer;
        command.formatBefore = descriptor.formatVersion;
        command.selectedBefore = command.selectedAfter = m_document->m_selected;
        descriptor.audioMixer = a_mixer;
        auto applied = apply_scene_structure(std::move(descriptor));
        if (!applied.has_value())
        {
            return applied;
        }
        command.formatAfter = m_document->m_scene.descriptor().formatVersion;
        m_document->append_command(std::move(command));
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.audio_mixer.callback"});
    }
}

Result<void> EditorApplication::edit_timeline(EditorTimelineEdit a_edit)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit || m_document->is_prefab() || m_document->revision() != a_edit.revision ||
        m_document->scene().descriptor().sceneId != a_edit.sceneId)
    {
        return Result<void>::failure(operation_error("Editor.timeline.unavailable"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->scene().descriptor();
        auto &timelines = descriptor.timelines;
        auto &next = a_edit.definition;
        const bool isNew = next.id.empty();
        const auto existing = std::ranges::find(timelines, next.id, &SceneTimeline::id);
        if ((isNew && a_edit.remove) || (!isNew && existing == timelines.end()))
        {
            return Result<void>::failure(operation_error("Editor.timeline.missing"));
        }
        if (!a_edit.remove && !isNew && *existing == next)
        {
            return Result<void>::success();
        }
        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::Timeline;
        command.timelineIndex = static_cast<std::size_t>(existing - timelines.begin());
        command.formatBefore = descriptor.formatVersion;
        command.selectedBefore = command.selectedAfter = m_document->m_selected;
        command.secondaryBefore = command.secondaryAfter = m_document->m_secondary;
        if (!isNew)
        {
            command.timelineBefore = *existing;
        }
        if (a_edit.remove)
        {
            timelines.erase(existing);
        }
        else
        {
            // 永続 ID は新規項目にだけ発行する。並べ替えや Redo では以前の参照を引き継ぐ
            const auto assign = [this](std::string &a_id)
            {
                if (a_id.empty())
                {
                    auto id = generate_id();
                    if (!id.has_value())
                    {
                        return Result<void>::failure(*id.try_error());
                    }
                    a_id = id.take_value();
                }
                return Result<void>::success();
            };
            auto assigned = assign(next.id);
            if (!assigned.has_value())
            {
                return assigned;
            }
            for (auto &track : next.tracks)
            {
                assigned = assign(track.id);
                if (!assigned.has_value())
                {
                    return assigned;
                }
                for (auto &event : track.events)
                {
                    assigned = assign(event.id);
                    if (!assigned.has_value())
                    {
                        return assigned;
                    }
                }
            }
            command.timelineAfter = next;
            if (isNew)
            {
                timelines.push_back(std::move(next));
            }
            else
            {
                *existing = std::move(next);
            }
        }
        auto applied = apply_scene_structure(std::move(descriptor));
        if (!applied.has_value())
        {
            return applied;
        }
        command.formatAfter = m_document->scene().descriptor().formatVersion;
        m_document->append_command(std::move(command));
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.timeline.callback"});
    }
}

Result<void> EditorApplication::set_ambient_light(std::optional<SceneAmbientLightDescriptor> a_ambientLight)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit || m_document->is_prefab())
    {
        return Result<void>::failure(operation_error("Editor.ambient_light.unavailable"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->scene().descriptor();
        if (descriptor.ambientLight == a_ambientLight)
        {
            return Result<void>::success();
        }
        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::AmbientLight;
        command.ambientLightBefore = descriptor.ambientLight;
        command.ambientLightAfter = a_ambientLight;
        command.formatBefore = descriptor.formatVersion;
        command.selectedBefore = m_document->m_selected;
        command.selectedAfter = m_document->m_selected;
        descriptor.ambientLight = a_ambientLight;
        auto applied = apply_scene_structure(std::move(descriptor));
        if (!applied.has_value())
        {
            return applied;
        }
        command.formatAfter = m_document->m_scene.descriptor().formatVersion;
        m_document->append_command(std::move(command));
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.ambient_light.callback"});
    }
}

Result<void> EditorApplication::set_skybox(std::optional<SceneSkyboxDescriptor> a_skybox)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit || m_document->is_prefab())
    {
        return Result<void>::failure(operation_error("Editor.skybox.unavailable"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->scene().descriptor();
        if (descriptor.skybox == a_skybox)
        {
            return Result<void>::success();
        }
        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::Skybox;
        command.skyboxBefore = descriptor.skybox;
        command.skyboxAfter = a_skybox;
        command.formatBefore = descriptor.formatVersion;
        command.selectedBefore = m_document->m_selected;
        command.selectedAfter = m_document->m_selected;
        descriptor.skybox = std::move(a_skybox);
        auto applied = apply_scene_structure(std::move(descriptor));
        if (!applied.has_value())
        {
            return applied;
        }
        command.formatAfter = m_document->m_scene.descriptor().formatVersion;
        m_document->append_command(std::move(command));
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.skybox.callback"});
    }
}

Result<void> EditorApplication::set_material(std::string_view a_objectId, std::string_view a_assetId,
                                            bool a_isDecal)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.set_material.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size() || descriptor.objects[index].mesh.has_value() == a_isDecal)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.set_material.object"});
        }
        auto &material = descriptor.objects[index].material;
        if (a_assetId == (material ? std::string_view(material->assetId) : std::string_view{}))
        {
            return Result<void>::success();
        }

        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::Material;
        command.object.objectId = a_objectId;
        command.materialBefore = material;
        if (!a_assetId.empty())
        {
            command.materialAfter = SceneMaterialDescriptor{std::string(a_assetId), a_isDecal};
        }
        command.formatBefore = descriptor.formatVersion;
        command.selectedBefore = m_document->m_selected;
        command.selectedAfter = m_document->m_selected;
        material = command.materialAfter;
        auto applied = apply_scene_structure(std::move(descriptor));
        if (!applied.has_value())
        {
            return applied;
        }
        command.formatAfter = m_document->m_scene.descriptor().formatVersion;
        m_document->append_command(std::move(command));
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.set_material.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.set_material.callback"});
    }
}

Result<void> EditorApplication::set_material_slot(std::string_view a_objectId, std::string_view a_slotId,
                                                   std::string_view a_assetId)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.set_material_slot.editing"));
    }
    if (!is_valid_model_material_slot_id(a_slotId) || (!a_assetId.empty() && !is_valid_uuid_text(a_assetId)))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.set_material_slot.id"});
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size() || !descriptor.objects[index].mesh)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.set_material_slot.object"});
        }
        auto &slots = descriptor.objects[index].materialSlotOverrides;
        const auto found = std::ranges::find(slots, a_slotId, &SceneMaterialSlotOverride::slotId);
        if (a_assetId == (found != slots.end() ? std::string_view(found->materialAssetId) : std::string_view{}))
        {
            return Result<void>::success();
        }
        if (a_assetId.empty())
        {
            slots.erase(found);
        }
        else if (found == slots.end())
        {
            slots.push_back({std::string(a_slotId), std::string(a_assetId)});
        }
        else
        {
            found->materialAssetId = a_assetId;
        }
        return apply_object_edit(std::move(descriptor), index);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.set_material_slot.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.set_material_slot.callback"});
    }
}

Result<void> EditorApplication::set_scripts(std::string_view a_objectId, std::vector<ScriptDescriptor> a_scripts)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.set_scripts.editing"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.set_scripts.object"});
        }
        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::Scripts;
        command.object.objectId = a_objectId;
        command.scriptsBefore = descriptor.objects[index].scripts;
        command.scriptsAfter = a_scripts;
        command.formatBefore = descriptor.formatVersion;
        command.selectedBefore = m_document->m_selected;
        command.selectedAfter = m_document->m_selected;
        descriptor.objects[index].scripts = std::move(a_scripts);
        auto scene = Scene::create(std::move(descriptor));
        if (!scene.has_value())
        {
            return Result<void>::failure(*scene.try_error());
        }
        auto text = serialize_document(*scene.try_value(), m_document->file());
        if (!text.has_value())
        {
            return Result<void>::failure(*text.try_error());
        }
        if (*text.try_value() == m_document->m_text)
        {
            return Result<void>::success();
        }
        command.formatAfter = scene.try_value()->descriptor().formatVersion;
        // Editor の Preview は Script 設定だけを持ち、登録・実行を行わない
        // 未知型も削除せず保存する。候補 World まで完成させてから正本を切り替える
        auto preview = prepare_preview(*scene.try_value());
        if (!preview.has_value())
        {
            return Result<void>::failure(*preview.try_error());
        }
        replace_preview(preview.take_value());
        m_document->m_scene = scene.take_value();
        m_document->m_text = text.take_value();
        m_document->append_command(std::move(command));
        ++m_document->m_revision;
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.set_scripts.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.set_scripts.callback"});
    }
}

Result<void> EditorApplication::set_script_values(std::string_view a_objectId, std::string_view a_instanceId,
                                                  const ScriptTypeDescriptor &a_type,
                                                  std::optional<std::span<const ScriptPropertyValue>> a_values)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.script_values.editing"));
    }
    try
    {
        const auto &descriptor = m_document->scene().descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.script_values.object"});
        }
        auto scripts = descriptor.objects[index].scripts;
        const auto script = std::ranges::find(scripts, a_instanceId, &ScriptDescriptor::instanceId);
        if (script == scripts.end())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.script_values.instance"});
        }
        auto binding = validate_script_binding(*script, a_type);
        if (!binding.has_value())
        {
            return binding;
        }
        if (a_values)
        {
            for (const auto &value : *a_values)
            {
                auto applied = apply_script_property_edit(*script, a_type, value);
                if (!applied.has_value())
                {
                    return applied;
                }
            }
        }
        else
        {
            // 参照の既定値も保存し、Asset Cook が Scene の依存を収集できるようにする
            for (const auto &property : a_type.properties)
            {
                if (property.can_edit())
                {
                    auto applied = apply_script_property_edit(*script, a_type, property.default_value());
                    if (!applied.has_value())
                    {
                        return applied;
                    }
                }
            }
        }
        return set_scripts(a_objectId, std::move(scripts));
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.script_values.callback"});
    }
}

void EditorApplication::forget_script_history(std::string_view a_typeId) noexcept
{
    const auto isRemoved = [a_typeId](const ScriptDescriptor &a_script) { return a_script.typeId == a_typeId; };
    for (auto &command : m_document->m_history)
    {
        // Object 全体の履歴からも消し、別の Component 操作の Undo / Redo で型を復活させない
        std::erase_if(command.object.scripts, isRemoved);
        std::erase_if(command.objectAfter.scripts, isRemoved);
        for (auto &removed : command.structuralObjects)
        {
            std::erase_if(removed.second.scripts, isRemoved);
        }
        for (auto &updated : command.updatedObjects)
        {
            std::erase_if(updated.second.scripts, isRemoved);
        }
        std::erase_if(command.scriptsBefore, isRemoved);
        std::erase_if(command.scriptsAfter, isRemoved);
    }
}

Result<void> EditorApplication::begin_transform_edit(std::string_view a_objectId)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.begin_transform_edit.active"));
    }
    const auto &descriptor = m_document->m_scene.descriptor();
    const auto index = find_object(descriptor, a_objectId);
    if (index == descriptor.objects.size() || !descriptor.objects[index].transform)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.transform.object"});
    }
    try
    {
        m_document->m_edit =
            SceneDocument::TransformEdit{std::string(a_objectId), *descriptor.objects[index].transform};
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.begin_transform_edit.allocation"});
    }
}

Result<void> EditorApplication::preview_transform(const math::floatTransform &a_transform)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (!m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.preview_transform.inactive"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        return change_transform(m_document->m_edit->objectId, a_transform);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.preview_transform.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.preview_transform.callback"});
    }
}

Result<void> EditorApplication::commit_transform_edit()
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (!m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.commit_transform_edit.inactive"));
    }
    try
    {
        const auto &descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, m_document->m_edit->objectId);
        const auto after = *descriptor.objects[index].transform;
        if (!same_transform(m_document->m_edit->before, after))
        {
            SceneDocument::Command command;
            command.object.objectId = m_document->m_edit->objectId;
            command.before = m_document->m_edit->before;
            command.after = after;
            command.selectedBefore = m_document->m_selected;
            command.selectedAfter = m_document->m_selected;
            m_document->append_command(std::move(command));
        }
        m_document->m_edit.reset();
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.commit_transform_edit.allocation"});
    }
}

Result<void> EditorApplication::cancel_transform_edit()
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (!m_document->m_edit)
    {
        return Result<void>::failure(operation_error("Editor.cancel_transform_edit.inactive"));
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto changed = change_transform(m_document->m_edit->objectId, m_document->m_edit->before);
        if (changed.has_value())
        {
            m_document->m_edit.reset();
        }
        return changed;
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.cancel_transform_edit.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.cancel_transform_edit.callback"});
    }
}

Result<void> EditorApplication::apply_history(bool a_isRedo, IFileSystem *a_files)
{
    if (m_document->m_edit || (a_isRedo ? !m_document->can_redo() : !m_document->can_undo()))
    {
        return Result<void>::failure(operation_error("Editor.history.unavailable"));
    }
    const auto index = a_isRedo ? m_document->m_cursor : m_document->m_cursor - 1;
    const auto &command = m_document->m_history[index];
    std::string selected = a_isRedo ? command.selectedAfter : command.selectedBefore;
    const bool changesObjects = command.kind == SceneDocument::CommandKind::AddObject ||
                                command.kind == SceneDocument::CommandKind::UpdatePrefab ||
                                command.kind == SceneDocument::CommandKind::AddObjects ||
                                command.kind == SceneDocument::CommandKind::DeleteObject;
    auto secondary = a_isRedo ? command.secondaryAfter : command.secondaryBefore;
    if (command.kind == SceneDocument::CommandKind::Transform)
    {
        auto result = change_transform(command.object.objectId, a_isRedo ? command.after : command.before);
        if (!result.has_value())
        {
            return result;
        }
    }
    else
    {
        auto descriptor = m_document->m_scene.descriptor();
        if (command.kind == SceneDocument::CommandKind::UpdatePrefab)
        {
            // 差分は計算し直さず、更新時点の配置と ID を元の順序に戻す
            const auto &previous = a_isRedo ? command.structuralObjects : command.updatedObjects;
            const auto &next = a_isRedo ? command.updatedObjects : command.structuralObjects;
            for (auto it = previous.rbegin(); it != previous.rend(); ++it)
            {
                if (it->first >= descriptor.objects.size() || descriptor.objects[it->first].objectId != it->second.objectId)
                {
                    return Result<void>::failure(operation_error("Editor.history.object_missing"));
                }
                descriptor.objects.erase(descriptor.objects.begin() + it->first);
            }
            for (const auto &[position, object] : next)
            {
                if (position > descriptor.objects.size())
                {
                    return Result<void>::failure(operation_error("Editor.history.object_index"));
                }
                descriptor.objects.insert(descriptor.objects.begin() + position, object);
            }
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        }
        else if (command.kind == SceneDocument::CommandKind::Timeline)
        {
            auto &items = descriptor.timelines;
            const auto &previous = a_isRedo ? command.timelineBefore : command.timelineAfter;
            const auto &next = a_isRedo ? command.timelineAfter : command.timelineBefore;
            const auto position = command.timelineIndex;
            if (position > items.size() ||
                (previous && (position == items.size() || items[position].id != previous->id)))
            {
                return Result<void>::failure(operation_error("Editor.history.timeline_missing"));
            }
            if (!next)
            {
                items.erase(items.begin() + position);
            }
            else if (previous)
            {
                items[position] = *next;
            }
            else
            {
                items.insert(items.begin() + position, *next);
            }
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        }
        else if (command.kind == SceneDocument::CommandKind::AmbientLight)
        {
            descriptor.ambientLight = a_isRedo ? command.ambientLightAfter : command.ambientLightBefore;
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        }
        else if (command.kind == SceneDocument::CommandKind::NavigationBake)
        {
            descriptor.navigationBake = a_isRedo ? command.bakeAfter : command.bakeBefore;
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        }
        else if (command.kind == SceneDocument::CommandKind::AudioMixer)
        {
            descriptor.audioMixer = a_isRedo ? command.mixerAfter : command.mixerBefore;
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        }
        else if (command.kind == SceneDocument::CommandKind::Skybox)
        {
            descriptor.skybox = a_isRedo ? command.skyboxAfter : command.skyboxBefore;
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        }
        else if (command.kind == SceneDocument::CommandKind::DeleteObject ||
                 command.kind == SceneDocument::CommandKind::AddObjects)
        {
            const bool isRemoving = a_isRedo == (command.kind == SceneDocument::CommandKind::DeleteObject);
            if (isRemoving)
            {
                for (auto removed = command.structuralObjects.rbegin(); removed != command.structuralObjects.rend();
                     ++removed)
                {
                    if (removed->first >= descriptor.objects.size() ||
                        descriptor.objects[removed->first].objectId != removed->second.objectId)
                    {
                        return Result<void>::failure(operation_error("Editor.history.object_missing"));
                    }
                    descriptor.objects.erase(descriptor.objects.begin() + removed->first);
                }
            }
            else
            {
                for (const auto &[position, object] : command.structuralObjects)
                {
                    if (position > descriptor.objects.size())
                    {
                        return Result<void>::failure(operation_error("Editor.history.object_index"));
                    }
                    descriptor.objects.insert(descriptor.objects.begin() + position, object);
                }
            }
        }
        else if (command.kind == SceneDocument::CommandKind::EditObject)
        {
            const auto object = find_object(descriptor, command.object.objectId);
            if (object == descriptor.objects.size())
            {
                return Result<void>::failure(operation_error("Editor.history.object_missing"));
            }
            const auto &restored = a_isRedo ? command.objectAfter : command.object;
            update_shared_controller(descriptor, descriptor.objects[object], restored);
            descriptor.objects[object] = restored;
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        }
        else if (command.kind == SceneDocument::CommandKind::Scripts ||
                 command.kind == SceneDocument::CommandKind::Material)
        {
            const auto object = find_object(descriptor, command.object.objectId);
            if (object == descriptor.objects.size())
            {
                return Result<void>::failure(operation_error("Editor.history.object_missing"));
            }
            if (command.kind == SceneDocument::CommandKind::Scripts)
            {
                descriptor.objects[object].scripts = a_isRedo ? command.scriptsAfter : command.scriptsBefore;
            }
            else
            {
                descriptor.objects[object].material = a_isRedo ? command.materialAfter : command.materialBefore;
            }
            // 最初の Script / Material 追加を Undo する場合は保存基準の形式まで戻す
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        }
        else if (a_isRedo)
        {
            if (command.objectIndex > descriptor.objects.size())
            {
                return Result<void>::failure(operation_error("Editor.history.object_index"));
            }
            descriptor.objects.insert(descriptor.objects.begin() + command.objectIndex, command.object);
        }
        else
        {
            const auto object = find_object(descriptor, command.object.objectId);
            if (object == descriptor.objects.size())
            {
                return Result<void>::failure(operation_error("Editor.history.object_missing"));
            }
            descriptor.objects.erase(descriptor.objects.begin() + object);
        }
        // Material 付きの最初の Object を取り消した場合も元の Scene 形式に戻す
        if (command.kind == SceneDocument::CommandKind::AddObject ||
            command.kind == SceneDocument::CommandKind::AddObjects)
        {
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        }
        auto applied = apply_scene_structure(std::move(descriptor), a_files,
                                             command.prefabWrite ? &*command.prefabWrite : nullptr, !a_isRedo);
        if (!applied.has_value())
        {
            return applied;
        }
    }
    // 選択だけは履歴後の利用者操作で変わり得るため、存在する ID だけを復元する
    if (!selected.empty() &&
        find_object(m_document->m_scene.descriptor(), selected) == m_document->m_scene.descriptor().objects.size())
        selected.clear();
    if (changesObjects || selected != m_document->m_selected)
    {
        m_document->m_secondary.swap(secondary);
    }
    m_document->m_selected.swap(selected);
    m_document->m_cursor = a_isRedo ? index + 1 : index;
    return Result<void>::success();
}

Result<void> EditorApplication::undo(IFileSystem *a_files)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        return apply_history(false, a_files);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.undo.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.undo.callback"});
    }
}
Result<void> EditorApplication::redo(IFileSystem *a_files)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    const ScopedFlag mutation(m_isMutating);
    try
    {
        return apply_history(true, a_files);
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.redo.allocation"});
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Editor.redo.callback"});
    }
}

Result<void> EditorApplication::synchronize_preview()
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (!m_world)
    {
        return Result<void>::failure(operation_error("Editor.preview.missing"));
    }
    const ScopedFlag mutation(m_isMutating);
    return m_world->update(std::chrono::nanoseconds{0});
}

Result<void> EditorApplication::shutdown()
{
    if (std::this_thread::get_id() != m_owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "Editor.shutdown.owner"});
    }
    if (m_isMutating)
    {
        return Result<void>::failure(operation_error("Editor.shutdown.reentrant"));
    }
    if (m_isStopped)
    {
        return Result<void>::success();
    }
    const ScopedFlag mutation(m_isMutating);
    if (m_world)
    {
        auto stopped = m_world->shutdown();
        if (!stopped.has_value())
        {
            return stopped;
        }
    }
    m_world.reset();
    m_instance.reset();
    m_isStopped = true;
    return Result<void>::success();
}
} // namespace cue
