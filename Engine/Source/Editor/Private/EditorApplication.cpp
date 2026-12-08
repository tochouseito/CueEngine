#include <Editor/EditorApplication.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <new>
#include <utility>

#include <Assets/BuiltinMesh.h>
#include <Foundation/ScopedFlag.h>
#include <Foundation/Uuid.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <SceneRuntime/RenderSceneExtraction.h>
#include <SceneRuntime/SceneInstantiation.h>

namespace cue
{
namespace
{
/// @brief 名前と属性の正本から Object の位置を検索する
std::size_t find_object(const SceneDescriptor &a_scene, std::string_view a_id) noexcept
{
    for (std::size_t index = 0; index < a_scene.objects.size(); ++index)
        if (a_scene.objects[index].objectId == a_id)
            return index;
    return a_scene.objects.size();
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
        a_text.pop_back();
    return a_text;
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
            return AppResult::failure({ErrorCategory::InvalidArgument, "Editor.create.content_root"});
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
                return AppResult::failure(*created.try_error());
            a_initialScene = created.take_value();
        }
        auto text = a_initialScene->serialize();
        if (!text.has_value())
            return AppResult::failure(*text.try_error());
        // Document の割当と候補 World の生成を公開前に全て終える
        auto document = std::make_unique<SceneDocument>(SceneDocument::ConstructionKey{}, std::move(*a_initialScene),
                                                        text.take_value(), app->m_config.sceneFile, hasLoadedScene);
        auto preview = app->prepare_preview(document->scene());
        if (!preview.has_value())
            return AppResult::failure(*preview.try_error());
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
Result<SceneRenderSnapshot> EditorApplication::preview_snapshot(bool a_includeObjectIds, EditorPreviewCamera a_camera)
{
    auto synchronized = synchronize_preview();
    if (!synchronized.has_value())
        return Result<SceneRenderSnapshot>::failure(*synchronized.try_error());
    const ScopedFlag mutation(m_isMutating);
    if (a_camera == EditorPreviewCamera::FirstActive)
    {
        return extract_render_scene(*m_world, a_includeObjectIds);
    }

    // Scene 編集で World が再生成されても、永続 ID から現在の Entity を解決する
    std::optional<EntityHandle> selected;
    if (!m_gameViewCameraId.empty())
    {
        const auto &scene = m_document->scene().descriptor();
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
    auto snapshot = extract_render_scene(*m_world, a_includeObjectIds, SceneCameraSource::Selected, std::nullopt,
                                         selected);
    if (snapshot.has_value() && !snapshot.try_value()->camera)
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
        return Result<void>::failure({ErrorCategory::WrongThread, "Editor.owner_thread"});
    if (m_isStopped || m_isMutating)
        return Result<void>::failure(operation_error("Editor.operation_state"));
    if (m_document && m_document->m_revision == (std::numeric_limits<std::uint64_t>::max)())
        return Result<void>::failure(operation_error("Editor.revision_exhausted"));
    return Result<void>::success();
}

Result<EditorApplication::PreparedPreview> EditorApplication::prepare_preview(const Scene &a_scene)
{
    auto world = m_config.createWorld ? m_config.createWorld() : World::create();
    if (!world.has_value())
        return Result<PreparedPreview>::failure(*world.try_error());
    auto candidate = world.take_value();
    if (!candidate)
        return Result<PreparedPreview>::failure(operation_error("Editor.preview.null_world"));
    auto instance = instantiate_scene(a_scene, *candidate);
    if (!instance.has_value())
        return Result<PreparedPreview>::failure(*instance.try_error());
    auto initialized = candidate->initialize();
    if (!initialized.has_value())
        return Result<PreparedPreview>::failure(*initialized.try_error());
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

Result<void> EditorApplication::apply_scene_structure(SceneDescriptor a_descriptor)
{
    auto scene = Scene::create(std::move(a_descriptor));
    if (!scene.has_value())
        return Result<void>::failure(*scene.try_error());
    auto text = scene.try_value()->serialize();
    if (!text.has_value())
        return Result<void>::failure(*text.try_error());
    auto preview = prepare_preview(*scene.try_value());
    if (!preview.has_value())
        return Result<void>::failure(*preview.try_error());
    replace_preview(preview.take_value());
    m_document->m_scene = scene.take_value();
    m_document->m_text = text.take_value();
    ++m_document->m_revision;
    return Result<void>::success();
}

Result<std::string> EditorApplication::generate_id()
{
    if (!m_config.generateId)
        return Result<std::string>::failure(operation_error("Editor.id_generator_missing"));
    auto id = m_config.generateId();
    if (!id.has_value())
        return id;
    if (!is_valid_uuid_text(*id.try_value()))
        return Result<std::string>::failure({ErrorCategory::InvalidArgument, "Editor.id_generator_invalid"});
    return id;
}

Result<Scene> EditorApplication::make_new_scene(std::string_view a_name)
{
    auto sceneId = generate_id();
    if (!sceneId.has_value())
        return Result<Scene>::failure(*sceneId.try_error());
    auto cameraId = generate_id();
    if (!cameraId.has_value())
        return Result<Scene>::failure(*cameraId.try_error());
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
        return access;
    if (m_document->m_edit)
        return Result<void>::failure(operation_error("Editor.new_scene.editing"));
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto scene = make_new_scene(a_name);
        if (!scene.has_value())
            return Result<void>::failure(*scene.try_error());
        auto text = scene.try_value()->serialize();
        if (!text.has_value())
            return Result<void>::failure(*text.try_error());
        auto document = std::make_unique<SceneDocument>(SceneDocument::ConstructionKey{}, scene.take_value(),
                                                        text.take_value(), std::nullopt, false);
        document->m_revision = m_document->m_revision + 1;
        auto preview = prepare_preview(document->scene());
        if (!preview.has_value())
            return Result<void>::failure(*preview.try_error());
        replace_preview(preview.take_value());
        m_document = std::move(document);
        m_gameViewCameraId.clear();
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

Result<Path> EditorApplication::validate_file(IFileSystem &a_files, const Path &a_file, bool a_isSaving)
{
    if (a_file.is_empty() || a_file.extension() != ".cuescene")
        return Result<Path>::failure({ErrorCategory::InvalidArgument, "Editor.scene_file.extension"});
    auto absolute = a_files.absolute_path(a_file);
    if (!absolute.has_value())
        return absolute;
    const Path path = absolute.take_value();
    if (!path.is_absolute())
        return Result<Path>::failure({ErrorCategory::InvalidArgument, "Editor.scene_file.absolute"});
    if (m_config.contentRoot)
    {
        const auto root = comparison_path(m_config.contentRoot->utf8());
        const auto destination = comparison_path(path.utf8());
        if (!destination.starts_with(root + '/'))
            return Result<Path>::failure({ErrorCategory::InvalidArgument, "Editor.scene_file.outside_content"});
    }
    // すべての親を調べ、字句上は Content 内でも Link から外へ出る経路を拒否する
    Path cursor = path;
    bool isLeaf = true;
    while (true)
    {
        auto info = a_files.stat(cursor);
        if (!info.has_value())
            return Result<Path>::failure(*info.try_error());
        if (*info.try_value())
        {
            const auto type = (**info.try_value()).type;
            if (type == FileType::Link || (isLeaf && type != FileType::Regular) ||
                (!isLeaf && type != FileType::Directory))
                return Result<Path>::failure({ErrorCategory::InvalidArgument, "Editor.scene_file.kind"});
        }
        else if (!isLeaf || !a_isSaving)
            return Result<Path>::failure({ErrorCategory::InvalidArgument, "Editor.scene_file.missing"});
        const auto parent = cursor.parent();
        if (parent.utf8() == cursor.utf8())
            break;
        cursor = parent;
        isLeaf = false;
    }
    return Result<Path>::success(path);
}

Result<void> EditorApplication::open_scene(IFileSystem &a_files, const Path &a_file)
{
    auto access = check_access();
    if (!access.has_value())
        return access;
    if (m_document->m_edit)
        return Result<void>::failure(operation_error("Editor.open_scene.editing"));
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto path = validate_file(a_files, a_file, false);
        if (!path.has_value())
            return Result<void>::failure(*path.try_error());
        auto scene = Scene::load(a_files, *path.try_value());
        if (!scene.has_value())
            return Result<void>::failure(*scene.try_error());
        auto text = scene.try_value()->serialize();
        if (!text.has_value())
            return Result<void>::failure(*text.try_error());
        auto document = std::make_unique<SceneDocument>(SceneDocument::ConstructionKey{}, scene.take_value(),
                                                        text.take_value(), path.take_value(), true);
        document->m_revision = m_document->m_revision + 1;
        auto preview = prepare_preview(document->scene());
        if (!preview.has_value())
            return Result<void>::failure(*preview.try_error());
        replace_preview(preview.take_value());
        m_document = std::move(document);
        m_gameViewCameraId.clear();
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

Result<FileSaveOutcome> EditorApplication::save_scene(IFileSystem &a_files, const Path &a_file)
{
    auto access = check_access();
    if (!access.has_value())
        return Result<FileSaveOutcome>::failure(*access.try_error());
    if (m_document->m_edit)
        return Result<FileSaveOutcome>::failure(operation_error("Editor.save_scene.editing"));
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto path = validate_file(a_files, a_file, true);
        if (!path.has_value())
            return Result<FileSaveOutcome>::failure(*path.try_error());
        // 公開後に Allocation 失敗を起こさないよう保存基準を先に所有する
        std::string savedText = m_document->m_text;
        std::optional<Path> savedPath = path.take_value();
        auto saved = a_files.replace_file(*savedPath, std::as_bytes(std::span{savedText}));
        if (!saved.has_value())
            return saved;
        m_document->m_file.swap(savedPath);
        // File の公開成功を編集上の保存基準にする。電源断への耐久性は成功値で別途伝える
        m_document->m_savedText.swap(savedText);
        m_document->m_hasSavedBaseline = true;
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

Result<std::string> EditorApplication::add_mesh_object(std::string_view a_name, std::string_view a_meshId,
                                                       std::string_view a_materialId)
{
    auto access = check_access();
    if (!access.has_value())
        return Result<std::string>::failure(*access.try_error());
    if (m_document->m_edit)
        return Result<std::string>::failure(operation_error("Editor.add_mesh_object.editing"));
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto id = generate_id();
        if (!id.has_value())
            return id;
        auto descriptor = m_document->m_scene.descriptor();
        if (find_object(descriptor, *id.try_value()) != descriptor.objects.size())
            return Result<std::string>::failure({ErrorCategory::InvalidArgument, "Editor.add_mesh_object.duplicate_id"});
        SceneObjectDescriptor object;
        object.objectId = *id.try_value();
        object.name = a_name;
        // 連番付きの候補が使用済みでも、次の候補は常に元の名前から組み立てる
        for (std::size_t suffix = 1; std::any_of(descriptor.objects.begin(), descriptor.objects.end(),
                                                 [&](const auto &a_object) { return a_object.name == object.name; });
             ++suffix)
            object.name = std::string(a_name) + '(' + std::to_string(suffix) + ')';
        object.transform.emplace();
        object.mesh.emplace(SceneMeshDescriptor{std::string(a_meshId)});
        if (!a_materialId.empty())
            object.material.emplace(SceneMaterialDescriptor{std::string(a_materialId)});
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
            return Result<std::string>::failure(*applied.try_error());
        command.formatAfter = m_document->m_scene.descriptor().formatVersion;
        m_document->m_selected.swap(selected);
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

Result<void> EditorApplication::apply_object_edit(SceneDescriptor a_descriptor, std::size_t a_index)
{
    SceneDocument::Command command;
    command.kind = SceneDocument::CommandKind::EditObject;
    command.object = m_document->m_scene.descriptor().objects[a_index];
    command.objectAfter = a_descriptor.objects[a_index];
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
        const auto collides = [&](std::string_view a_candidate)
        {
            return std::ranges::any_of(descriptor.objects, [&](const SceneObjectDescriptor &a_other)
            {
                return &a_other != &object && a_other.name == a_candidate;
            });
        };
        std::string name(a_name);
        if (collides(name))
        {
            // 連番付きの名前を入れ直しても接尾辞を二重にしない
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

Result<void> EditorApplication::delete_object(std::string_view a_objectId)
{
    auto access = check_access();
    if (!access.has_value())
        return access;
    if (m_document->m_edit)
        return Result<void>::failure(operation_error("Editor.delete_object.editing"));
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size())
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.delete_object.id"});

        // 元の並びと子孫の定義を一度に復元できるよう、削除する行をまとめて記録する
        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::DeleteObject;
        command.selectedBefore = m_document->m_selected;
        command.selectedAfter = command.selectedBefore;
        const auto count = descriptor.objects.size();
        const auto parents = m_document->m_scene.parents();
        std::vector<SceneObjectDescriptor> remaining;
        remaining.reserve(count);
        for (std::size_t member = 0; member < count; ++member)
        {
            auto ancestor = member;
            while (ancestor != count && ancestor != index)
            {
                ancestor = parents.empty() ? count : parents[ancestor].value_or(count);
            }
            auto &removed = descriptor.objects[member];
            if (ancestor == index)
            {
                if (removed.objectId == command.selectedAfter)
                {
                    command.selectedAfter.clear();
                }
                command.removedObjects.emplace_back(member, std::move(removed));
            }
            else
            {
                remaining.push_back(std::move(removed));
            }
        }
        descriptor.objects = std::move(remaining);

        auto applied = apply_scene_structure(std::move(descriptor));
        if (!applied.has_value())
            return applied;
        if (command.selectedAfter.empty())
            m_document->m_selected.clear();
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

Result<void> EditorApplication::select_object(std::string_view a_objectId)
{
    auto access = check_access();
    if (!access.has_value())
        return access;
    if (m_document->m_edit)
        return Result<void>::failure(operation_error("Editor.select_object.editing"));
    if (!a_objectId.empty() &&
        find_object(m_document->m_scene.descriptor(), a_objectId) == m_document->m_scene.descriptor().objects.size())
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.select_object.id"});
    try
    {
        m_document->m_selected = a_objectId;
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
        return Result<void>::failure(operation_error("Editor.preview.missing"));
    auto entity = m_world->find_by_id(*m_instance, a_id);
    if (!entity.has_value())
        return Result<void>::failure(*entity.try_error());
    auto component = m_world->get_component<TransformComponent>(*entity.try_value());
    if (!component.has_value())
        return Result<void>::failure(*component.try_error());
    auto changed = (*component.try_value())->set_local(a_value);
    if (!changed.has_value())
        return changed;
    auto synchronized = m_world->update(std::chrono::nanoseconds{0});
    if (!synchronized.has_value())
    {
        // Preview は派生値なので、異常失敗した World は編集正本から復元する
        auto recovery = prepare_preview(m_document->m_scene);
        if (recovery.has_value())
            replace_preview(recovery.take_value());
        return synchronized;
    }
    return Result<void>::success();
}

Result<void> EditorApplication::change_transform(std::string_view a_id, const math::floatTransform &a_value)
{
    auto descriptor = m_document->m_scene.descriptor();
    const auto index = find_object(descriptor, a_id);
    if (index == descriptor.objects.size() || !descriptor.objects[index].transform)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.transform.object"});
    if (same_transform(*descriptor.objects[index].transform, a_value))
        return Result<void>::success();
    descriptor.objects[index].transform = a_value;
    auto scene = Scene::create(std::move(descriptor));
    if (!scene.has_value())
        return Result<void>::failure(*scene.try_error());
    auto text = scene.try_value()->serialize();
    if (!text.has_value())
        return Result<void>::failure(*text.try_error());
    auto applied = apply_preview_transform(a_id, a_value);
    if (!applied.has_value())
        return applied;
    m_document->m_scene = scene.take_value();
    m_document->m_text = text.take_value();
    ++m_document->m_revision;
    return Result<void>::success();
}

Result<void> EditorApplication::set_transform(std::string_view a_objectId, const math::floatTransform &a_transform)
{
    auto access = check_access();
    if (!access.has_value())
        return access;
    if (m_document->m_edit)
        return Result<void>::failure(operation_error("Editor.set_transform.editing"));
    const ScopedFlag mutation(m_isMutating);
    try
    {
        const auto &descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size() || !descriptor.objects[index].transform)
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.transform.object"});
        const auto before = *descriptor.objects[index].transform;
        if (same_transform(before, a_transform))
            return Result<void>::success();
        SceneDocument::Command command;
        command.object.objectId = a_objectId;
        command.before = before;
        command.after = a_transform;
        command.selectedBefore = m_document->m_selected;
        command.selectedAfter = m_document->m_selected;
        auto changed = change_transform(a_objectId, a_transform);
        if (!changed.has_value())
            return changed;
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
            break;
        case EditorComponentKind::Camera:
            if (!object.camera)
            {
                return missing();
            }
            object.camera.reset();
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

Result<void> EditorApplication::set_component_values(std::string_view a_objectId,
                                                     const editorComponentValues &a_values)
{
    if (const auto *transform = std::get_if<math::floatTransform>(&a_values))
    {
        return set_transform(a_objectId, *transform);
    }
    if (const auto *material = std::get_if<SceneMaterialDescriptor>(&a_values))
    {
        return set_material(a_objectId, material->assetId);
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
            if (object.mesh->assetId == mesh->assetId)
            {
                return Result<void>::success();
            }
            object.mesh = *mesh;
        }
        else if (const auto *camera = std::get_if<SceneCameraDescriptor>(&a_values); camera && object.camera)
        {
            const auto &before = *object.camera;
            if (camera->verticalFovRadians == before.verticalFovRadians && camera->nearClip == before.nearClip &&
                camera->farClip == before.farClip)
            {
                return Result<void>::success();
            }
            object.camera = *camera;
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

Result<void> EditorApplication::set_material(std::string_view a_objectId, std::string_view a_assetId)
{
    auto access = check_access();
    if (!access.has_value())
        return access;
    if (m_document->m_edit)
        return Result<void>::failure(operation_error("Editor.set_material.editing"));
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size() || !descriptor.objects[index].mesh)
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.set_material.object"});
        auto &material = descriptor.objects[index].material;
        if (a_assetId == (material ? std::string_view(material->assetId) : std::string_view{}))
            return Result<void>::success();

        SceneDocument::Command command;
        command.kind = SceneDocument::CommandKind::Material;
        command.object.objectId = a_objectId;
        command.materialBefore = material;
        if (!a_assetId.empty())
            command.materialAfter = SceneMaterialDescriptor{std::string(a_assetId)};
        command.formatBefore = descriptor.formatVersion;
        command.selectedBefore = m_document->m_selected;
        command.selectedAfter = m_document->m_selected;
        material = command.materialAfter;
        auto applied = apply_scene_structure(std::move(descriptor));
        if (!applied.has_value())
            return applied;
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

Result<void> EditorApplication::set_scripts(std::string_view a_objectId, std::vector<ScriptDescriptor> a_scripts)
{
    auto access = check_access();
    if (!access.has_value())
        return access;
    if (m_document->m_edit)
        return Result<void>::failure(operation_error("Editor.set_scripts.editing"));
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto descriptor = m_document->m_scene.descriptor();
        const auto index = find_object(descriptor, a_objectId);
        if (index == descriptor.objects.size())
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.set_scripts.object"});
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
            return Result<void>::failure(*scene.try_error());
        auto text = scene.try_value()->serialize();
        if (!text.has_value())
            return Result<void>::failure(*text.try_error());
        if (*text.try_value() == m_document->m_text)
            return Result<void>::success();
        command.formatAfter = scene.try_value()->descriptor().formatVersion;
        // Editor の Preview は Script 設定だけを持ち、登録・実行を行わない
        // 未知型も削除せず保存する。候補 World まで完成させてから正本を切り替える
        auto preview = prepare_preview(*scene.try_value());
        if (!preview.has_value())
            return Result<void>::failure(*preview.try_error());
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
        for (auto &removed : command.removedObjects)
        {
            std::erase_if(removed.second.scripts, isRemoved);
        }
        std::erase_if(command.scriptsBefore, isRemoved);
        std::erase_if(command.scriptsAfter, isRemoved);
    }
}

Result<void> EditorApplication::begin_transform_edit(std::string_view a_objectId)
{
    auto access = check_access();
    if (!access.has_value())
        return access;
    if (m_document->m_edit)
        return Result<void>::failure(operation_error("Editor.begin_transform_edit.active"));
    const auto &descriptor = m_document->m_scene.descriptor();
    const auto index = find_object(descriptor, a_objectId);
    if (index == descriptor.objects.size() || !descriptor.objects[index].transform)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.transform.object"});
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
        return access;
    if (!m_document->m_edit)
        return Result<void>::failure(operation_error("Editor.preview_transform.inactive"));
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
        return access;
    if (!m_document->m_edit)
        return Result<void>::failure(operation_error("Editor.commit_transform_edit.inactive"));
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
        return access;
    if (!m_document->m_edit)
        return Result<void>::failure(operation_error("Editor.cancel_transform_edit.inactive"));
    const ScopedFlag mutation(m_isMutating);
    try
    {
        auto changed = change_transform(m_document->m_edit->objectId, m_document->m_edit->before);
        if (changed.has_value())
            m_document->m_edit.reset();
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

Result<void> EditorApplication::apply_history(bool a_isRedo)
{
    if (m_document->m_edit || (a_isRedo ? !m_document->can_redo() : !m_document->can_undo()))
        return Result<void>::failure(operation_error("Editor.history.unavailable"));
    const auto index = a_isRedo ? m_document->m_cursor : m_document->m_cursor - 1;
    const auto &command = m_document->m_history[index];
    std::string selected = a_isRedo ? command.selectedAfter : command.selectedBefore;
    if (command.kind == SceneDocument::CommandKind::Transform)
    {
        auto result = change_transform(command.object.objectId, a_isRedo ? command.after : command.before);
        if (!result.has_value())
            return result;
    }
    else
    {
        auto descriptor = m_document->m_scene.descriptor();
        if (command.kind == SceneDocument::CommandKind::DeleteObject)
        {
            if (a_isRedo)
            {
                for (auto removed = command.removedObjects.rbegin(); removed != command.removedObjects.rend(); ++removed)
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
                for (const auto &[position, object] : command.removedObjects)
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
            descriptor.objects[object] = a_isRedo ? command.objectAfter : command.object;
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        }
        else if (command.kind == SceneDocument::CommandKind::Scripts ||
                 command.kind == SceneDocument::CommandKind::Material)
        {
            const auto object = find_object(descriptor, command.object.objectId);
            if (object == descriptor.objects.size())
                return Result<void>::failure(operation_error("Editor.history.object_missing"));
            if (command.kind == SceneDocument::CommandKind::Scripts)
                descriptor.objects[object].scripts = a_isRedo ? command.scriptsAfter : command.scriptsBefore;
            else
                descriptor.objects[object].material = a_isRedo ? command.materialAfter : command.materialBefore;
            // 最初の Script / Material 追加を Undo する場合は保存基準の形式まで戻す
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        }
        else if (a_isRedo)
        {
            if (command.objectIndex > descriptor.objects.size())
                return Result<void>::failure(operation_error("Editor.history.object_index"));
            descriptor.objects.insert(descriptor.objects.begin() + command.objectIndex, command.object);
        }
        else
        {
            const auto object = find_object(descriptor, command.object.objectId);
            if (object == descriptor.objects.size())
                return Result<void>::failure(operation_error("Editor.history.object_missing"));
            descriptor.objects.erase(descriptor.objects.begin() + object);
        }
        // Material 付きの最初の Object を取り消した場合も元の Scene 形式に戻す
        if (command.kind == SceneDocument::CommandKind::AddObject)
            descriptor.formatVersion = a_isRedo ? command.formatAfter : command.formatBefore;
        auto applied = apply_scene_structure(std::move(descriptor));
        if (!applied.has_value())
            return applied;
    }
    // 選択だけは履歴後の利用者操作で変わり得るため、存在する ID だけを復元する
    if (!selected.empty() &&
        find_object(m_document->m_scene.descriptor(), selected) == m_document->m_scene.descriptor().objects.size())
        selected.clear();
    m_document->m_selected.swap(selected);
    m_document->m_cursor = a_isRedo ? index + 1 : index;
    return Result<void>::success();
}

Result<void> EditorApplication::undo()
{
    auto access = check_access();
    if (!access.has_value())
        return access;
    const ScopedFlag mutation(m_isMutating);
    try
    {
        return apply_history(false);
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
Result<void> EditorApplication::redo()
{
    auto access = check_access();
    if (!access.has_value())
        return access;
    const ScopedFlag mutation(m_isMutating);
    try
    {
        return apply_history(true);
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
        return access;
    if (!m_world)
        return Result<void>::failure(operation_error("Editor.preview.missing"));
    const ScopedFlag mutation(m_isMutating);
    return m_world->update(std::chrono::nanoseconds{0});
}

Result<void> EditorApplication::shutdown()
{
    if (std::this_thread::get_id() != m_owner)
        return Result<void>::failure({ErrorCategory::WrongThread, "Editor.shutdown.owner"});
    if (m_isMutating)
        return Result<void>::failure(operation_error("Editor.shutdown.reentrant"));
    if (m_isStopped)
        return Result<void>::success();
    const ScopedFlag mutation(m_isMutating);
    if (m_world)
    {
        auto stopped = m_world->shutdown();
        if (!stopped.has_value())
            return stopped;
    }
    m_world.reset();
    m_instance.reset();
    m_isStopped = true;
    return Result<void>::success();
}
} // namespace cue
