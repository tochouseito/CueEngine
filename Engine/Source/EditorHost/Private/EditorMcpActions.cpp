#include "EditorMcpBridge.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <EditorHost/EditorHost.h>
#include <Foundation/JsonString.h>
#include <Foundation/Uuid.h>
#include <Foundation/Windows/Uuid.h>

#include "EditorEditingState.h"

namespace cue
{
namespace
{
/// @brief 名前に含まれる空白は維持し、固定フィールドだけを順に切り出す
[[nodiscard]] std::string_view token(std::string_view &a_line) noexcept
{
    const auto space = a_line.find(' ');
    const auto field = a_line.substr(0, space);
    a_line.remove_prefix(space == std::string_view::npos ? a_line.size() : space + 1);
    return field;
}

/// @brief 数字の後の余計なデータと範囲外の整数を受け付けない
[[nodiscard]] bool parse_unsigned(std::string_view a_token, std::uint64_t &a_result) noexcept
{
    if (a_token.empty())
    {
        return false;
    }
    const auto end = a_token.data() + a_token.size();
    const auto parsed = std::from_chars(a_token.data(), end, a_result);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

/// @brief Node 側で接続待ちに消費した時間も差し引く
[[nodiscard]] std::uint64_t now_ms() noexcept
{
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

/// @brief 論理値を JSON のリテラルにする
[[nodiscard]] std::string boolean(bool a_value)
{
    return a_value ? "true" : "false";
}

/// @brief 操作の失敗を通信断や対象の欠落と区別して返す
[[nodiscard]] std::string failure(std::string_view a_error)
{
    return R"({"error":)" + quote_json_string(a_error) + "}";
}

/// @brief Hierarchy と Inspector で同じ永続 ID と親 ID を返す
[[nodiscard]] std::string object_summary(const SceneObjectDescriptor &a_object)
{
    // Inspector と同じく子も配置元を返し、旧 Scene ではルートに保存された ID を使う
    const auto source = a_object.prefabLink
                            ? quote_json_string(a_object.prefabLink->prefabId)
                            : (a_object.prefabSourceId ? quote_json_string(*a_object.prefabSourceId) : "null");
    return R"({"objectId":)" + quote_json_string(a_object.objectId) + R"(,"name":)" + quote_json_string(a_object.name) +
           R"(,"active":)" + boolean(a_object.isActive) + R"(,"parentId":)" +
           (a_object.parentObjectId ? quote_json_string(*a_object.parentObjectId) : "null") + R"(,"sourcePrefabId":)" +
           source + "}";
}

/// @brief Script や Component ごとの独自変換を避け、保存形式のフィールドを対象 Object だけ返す
[[nodiscard]] Result<std::string> inspect_fields(const Scene &a_scene, const SceneObjectDescriptor &a_object)
{
    auto text = a_scene.serialize();
    if (!text.has_value())
    {
        return Result<std::string>::failure(*text.try_error());
    }
    const std::string_view data = *text.try_value();
    const auto header = "\n[object " + a_object.objectId + "]\n";
    const auto found = data.find(header);
    if (found == std::string_view::npos)
    {
        return Result<std::string>::failure({ErrorCategory::InvalidState, "Editor.MCP.object_fields"});
    }
    const auto fields = data.substr(found + header.size());
    return Result<std::string>::success(quote_json_string(fields.substr(0, fields.find("\n[object "))));
}
} // namespace

std::string EditorMcpBridge::describe(const EditorHost &a_host)
{
    const auto &doc = a_host.m_editing->application->document();
    const auto &scene = doc.scene().descriptor();
    const auto &project = *a_host.project();
    std::string state =
        R"("source":"authoring","projectId":)" + quote_json_string(project.descriptor().projectId) +
        R"(,"projectName":)" + quote_json_string(project.descriptor().name) + R"(,"sceneId":)" +
        quote_json_string(scene.sceneId) + R"(,"sceneName":)" + quote_json_string(scene.name) + R"(,"file":)" +
        (doc.file() ? quote_json_string(doc.file()->utf8()) : "null") + R"(,"objectCount":)" +
        std::to_string(scene.objects.size()) + R"(,"selection":)" +
        (doc.selected_object_id().empty() ? "null" : quote_json_string(doc.selected_object_id())) +
        R"(,"secondaryCount":)" + std::to_string(doc.secondary_selection().size()) + R"(,"dirty":)" +
        boolean(doc.is_dirty()) + R"(,"canUndo":)" + boolean(doc.can_undo()) + R"(,"canRedo":)" +
        boolean(doc.can_redo()) + R"(,"draft":)" + boolean(doc.is_transform_editing()) + R"(,"revision":)" +
        std::to_string(doc.revision()) + R"(,"playState":)" + quote_json_string(play_state_name(a_host.play_state())) +
        R"(,"canControl":)" + boolean(m_allowControl) + R"(,"canEdit":)" +
        boolean(m_allowControl && a_host.can_open_project() && !doc.is_transform_editing() && !doc.is_prefab());

    // 同じファイルを開き直すときも、同名の別 Project や別 Process の要求を引き継がない
    auto context = std::to_string(a_host.m_projectGeneration) + state;
    for (const auto &id : doc.secondary_selection())
    {
        context += id;
    }
    if (context != m_context)
    {
        auto generation = create_windows_uuid();
        if (!generation.has_value())
        {
            m_generation.clear();
            m_context.clear();
            return {};
        }
        m_generation = generation.take_value();
        m_context = std::move(context);
    }
    return "{" + state + R"(,"generation":)" + quote_json_string(m_generation) + "}";
}

std::string EditorMcpBridge::dispatch(EditorHost &a_host, std::string_view a_request)
{
    // 既存の Editor 操作と同じ Owner Thread 境界に限定する
    if (std::this_thread::get_id() != a_host.m_ownerId || a_host.m_isStepping || !a_host.m_editing ||
        !a_host.m_editing->application || !a_host.project())
    {
        return failure("no_project");
    }
    if (std::ranges::any_of(a_request, [](unsigned char a_byte) { return a_byte < 32; }))
    {
        return failure("invalid_request");
    }
    std::uint64_t deadline = 0;
    const auto now = now_ms();
    if (!parse_unsigned(token(a_request), deadline) || deadline <= now || deadline - now > 30000)
    {
        return failure("expired");
    }
    const auto action = token(a_request);
    const auto generation = token(a_request);
    const auto sceneId = token(a_request);
    const auto target = token(a_request);
    const auto name = a_request;
    if (target.empty() || (action != "RENAME" && !name.empty()))
    {
        return failure("invalid_request");
    }

    auto &editing = *a_host.m_editing;
    auto &app = *editing.application;
    const auto &doc = app.document();
    const auto &scene = doc.scene().descriptor();
    const auto before = describe(a_host);
    if (before.empty())
    {
        return failure("generation_unavailable");
    }
    if (action == "SCENE" && generation == "-" && sceneId == "-" && target == "-")
    {
        return R"({"scene":)" + before + "}";
    }
    if (generation != m_generation || sceneId != scene.sceneId)
    {
        return failure("stale_target");
    }

    // 一度に返す件数を制限する。途中で編集された場合は次ページの要求を拒否する
    if (action == "LIST")
    {
        std::uint64_t offset = 0;
        if (!parse_unsigned(target, offset) || offset > scene.objects.size())
        {
            return failure("invalid_offset");
        }
        const auto end = (std::min)(scene.objects.size(), static_cast<std::size_t>(offset) + 16);
        std::string result = R"({"scene":)" + before + R"(,"objects":[)";
        for (auto i = static_cast<std::size_t>(offset); i < end; ++i)
        {
            if (i != offset)
            {
                result += ',';
            }
            result += object_summary(scene.objects[i]);
        }
        return result + R"(],"nextOffset":)" + (end == scene.objects.size() ? "null" : std::to_string(end)) + "}";
    }
    if (action == "INSPECT")
    {
        const auto it = std::ranges::find(scene.objects, target, &SceneObjectDescriptor::objectId);
        if (it == scene.objects.end())
        {
            return failure("object_missing");
        }
        auto fields = inspect_fields(doc.scene(), *it);
        if (!fields.has_value())
        {
            return failure(fields.try_error()->operation);
        }
        return R"({"scene":)" + before + R"(,"object":)" + object_summary(*it) + R"(,"fields":)" + fields.take_value() +
               "}";
    }

    // MCP クライアントの許可とは独立して、起動時の明示指定を必須とする
    if (!m_allowControl)
    {
        return failure("read_only");
    }
    if (doc.is_prefab() || doc.is_transform_editing() || (action != "STOP" && !a_host.can_open_project()))
    {
        return failure("editor_busy");
    }
    if (action == "SELECT" || action == "RENAME")
    {
        if (!is_valid_uuid_text(target))
        {
            return failure("invalid_object");
        }
    }
    else if (target != "-")
    {
        return failure("invalid_request");
    }

    // 実行直前に再確認する。受信後にデバッガー等で長時間止まっていた要求を実行しない
    if (now_ms() >= deadline)
    {
        return failure("expired");
    }
    auto apply = [&]() -> Result<void>
    {
        if (action == "SELECT")
        {
            auto selected = app.select_object(target);
            if (selected.has_value())
            {
                editing.pendingPick.reset();
                editing.lastSurface.reset();
            }
            return selected;
        }
        if (action == "RENAME")
        {
            return app.rename_object(target, name);
        }
        if (action == "SAVE")
        {
            // 別ファイル指定、保存ダイアログや上書き確認を必要とする保存は行わない
            if (!doc.file() || doc.needs_overwrite_confirmation())
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "save_requires_ui"});
            }
            auto saved = a_host.save_editor_scene(false);
            if (!saved.has_value())
            {
                return Result<void>::failure(*saved.try_error());
            }
            if (!*saved.try_value())
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "save_cancelled"});
            }
            return Result<void>::success();
        }
        if (action == "PLAY")
        {
            return a_host.start_play();
        }
        if (action == "STOP" &&
            (a_host.play_state() == PlayState::Running || a_host.play_state() == PlayState::Starting))
        {
            return a_host.stop_play();
        }
        return Result<void>::failure({ErrorCategory::InvalidArgument, "invalid_action"});
    };
    const auto applied = apply();
    if (!applied.has_value())
    {
        return failure(applied.try_error()->operation);
    }

    // 保存や同名への変更で Revision が進まない場合も、同じ要求を後から再実行させない
    m_context.clear();
    const auto after = describe(a_host);
    if (after.empty())
    {
        return failure("applied_refresh_required");
    }
    return R"({"action":)" + quote_json_string(action) + R"(,"target":)" + quote_json_string(target) + R"(,"before":)" +
           before + R"(,"scene":)" + after + "}";
}
} // namespace cue
