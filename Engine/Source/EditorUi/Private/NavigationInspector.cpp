#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

#include <SceneRuntime/NavigationBake.h>

namespace cue
{
namespace
{
/// @brief 選択した Object の親を辿り、実行時と同じ順番で Local 行列を連結する
[[nodiscard]] std::optional<math::float4x4> navigation_matrix(const SceneObjectDescriptor &a_object,
                                                              const SceneDescriptor &a_scene)
{
    const auto *object = &a_object;
    math::float4x4 world;
    for (std::size_t depth = 0; depth < a_scene.objects.size() && object->transform; ++depth)
    {
        auto local = object->transform->to_matrix();
        if (!local.has_value())
        {
            return {};
        }
        world = world * *local.try_value();
        if (!object->parentObjectId)
        {
            return world;
        }
        const auto parent =
            std::ranges::find(a_scene.objects, *object->parentObjectId, &SceneObjectDescriptor::objectId);
        if (parent == a_scene.objects.end())
        {
            return {};
        }
        object = &*parent;
    }
    return {};
}

/// @brief 変更時のみ同一の生成器で経路も算出し、Editor には描画用の座標だけを残す
void preview_navigation(EditorUiState::NavigationPreview &a_preview, const SceneDescriptor &a_scene,
                        const SceneObjectDescriptor &a_object, std::uint64_t a_revision,
                        const EditorUiContext &a_context)
{
    const auto &settings = *a_object.navigation;
    if (!a_preview.generated || a_preview.sceneId != a_scene.sceneId || a_preview.objectId != a_object.objectId ||
        a_preview.revision != a_revision || a_preview.isPlaying != a_context.isPlaying)
    {
        a_preview = {};
        a_preview.sceneId = a_scene.sceneId;
        a_preview.objectId = a_object.objectId;
        a_preview.revision = a_revision;
        a_preview.isPlaying = a_context.isPlaying;
        a_preview.generated = true;
        const auto profile = settings.role == NavigationRole::Agent
                                 ? settings
                                 : navigation_bake_profile(a_scene, settings.connectionGroup);
        auto geometry = collect_navigation_geometry(a_scene, settings.connectionGroup, a_context.navigationModel);
        if (!geometry.has_value())
        {
            a_preview.error = geometry.try_error()->operation;
        }
        else
        {
            const auto &source = *geometry.try_value();
            auto built = a_scene.navigationBake.empty()
                             ? Navigation::build(source, profile)
                             : Navigation::from_bake(a_scene.navigationBake, source, profile);
            if (!a_scene.navigationBake.empty())
            {
                a_preview.restoredBake = built.has_value();
                if (!built.has_value())
                {
                    built = Navigation::build(source, profile);
                }
            }
            if (built.has_value())
            {
                a_preview.edges = (*built.try_value())->edges();
                if (settings.role == NavigationRole::Agent)
                {
                    if (const auto matrix = navigation_matrix(a_object, a_scene))
                    {
                        const auto &p = matrix->values[3];
                        a_preview.path = (*built.try_value())->route({p[0], p[1], p[2]}, settings.destination);
                    }
                }
            }
            else
            {
                a_preview.error = built.try_error()->operation;
            }
        }
    }
    if (!a_scene.navigationBake.empty())
    {
        ImGui::TextDisabled("%s", a_preview.restoredBake
                                      ? a_context.text("Using baked tiles", "保存済みタイルを使用中")
                                      : a_context.text("Bake does not match this preview.",
                                                       "この条件では保存済みタイルを使用できません。"));
    }
    if (a_preview.edges.empty())
    {
        ImGui::TextWrapped("%s %s", a_context.text("No walkable surface", "歩行可能な床がありません"),
                           a_preview.error.c_str());
        return;
    }
    // XZ 平面で歩行可能な辺を青、目的地への経路を橙で表示する
    const auto &edges = a_preview.edges;
    ImVec2 low{edges[0].x, edges[0].z};
    ImVec2 high = low;
    for (const auto &p : edges)
    {
        low = {(std::min)(low.x, p.x), (std::min)(low.y, p.z)};
        high = {(std::max)(high.x, p.x), (std::max)(high.y, p.z)};
    }
    const auto origin = ImGui::GetCursorScreenPos();
    const ImVec2 size{(std::max)(ImGui::GetContentRegionAvail().x, 48.0f), 190};
    const float ratio = (std::min)((size.x - 18) / (std::max)(high.x - low.x, 0.01f),
                                   (size.y - 18) / (std::max)(high.y - low.y, 0.01f));
    const auto screen = [&](math::float3 p)
    {
        return ImVec2{origin.x + size.x * 0.5f + (p.x - (low.x + high.x) * 0.5f) * ratio,
                      origin.y + size.y * 0.5f - (p.z - (low.y + high.y) * 0.5f) * ratio};
    };
    ImGui::Dummy(size);
    auto *draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(origin, {origin.x + size.x, origin.y + size.y}, IM_COL32(25, 30, 35, 255), 4);
    for (std::size_t i = 1; i < edges.size(); i += 2)
    {
        draw->AddLine(screen(edges[i - 1]), screen(edges[i]), IM_COL32(58, 180, 230, 255), 1.5f);
    }
    const auto &path = a_preview.path;
    for (std::size_t i = 1; i < path.size(); ++i)
    {
        draw->AddLine(screen(path[i - 1]), screen(path[i]), IM_COL32(255, 170, 65, 255), 2.5f);
    }
    if (!path.empty())
    {
        draw->AddCircleFilled(screen(path.front()), 4, IM_COL32(90, 235, 160, 255));
        draw->AddCircleFilled(screen(path.back()), 4, IM_COL32(255, 160, 70, 255));
    }
    else if (settings.role == NavigationRole::Agent)
    {
        ImGui::TextUnformatted(a_context.text("Unreachable", "到達できません"));
    }
}
} // namespace

void draw_navigation_inspector(const SceneObjectDescriptor &a_object, const SceneDescriptor &a_scene,
                               std::uint64_t a_revision, const EditorUiContext &a_context, EditorUiState &a_state,
                               std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    auto settings = *a_object.navigation;
    const std::array roles{a_context.text("Surface", "歩行面"), a_context.text("Obstacle", "障害物"),
                           a_context.text("Agent", "エージェント"), a_context.text("Link", "リンク")};
    int role = static_cast<int>(settings.role);
    {
        const EditorDisabledScope disabled(!a_canEdit);
        draw_inspector_field_label(a_context.text("Role", "種類"));
        bool changed = ImGui::Combo("##NavRole", &role, roles.data(), static_cast<int>(roles.size()));
        settings.role = static_cast<NavigationRole>(role);
        draw_inspector_field_label(a_context.text("Enabled", "有効"));
        changed |= ImGui::Checkbox("##NavEnabled", &settings.isEnabled);
        draw_inspector_field_label(a_context.text("Connection group", "接続グループ"));
        changed |= ImGui::InputScalar("##NavGroup", ImGuiDataType_U32, &settings.connectionGroup);
        ImGui::TextWrapped("%s",
                           a_context.text("0 keeps each scene separate. Matching nonzero groups connect across scenes.",
                                          "0 はシーン内のみ。0 以外は同じ番号のシーン間で接続します。"));
        const auto field = [&](const char *a_name, const char *a_id, float &a_value, float a_min, float a_max)
        {
            draw_inspector_field_label(a_name);
            changed |= ImGui::DragFloat(a_id, &a_value, 0.01f, a_min, a_max, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        };
        if (settings.role == NavigationRole::Surface || settings.role == NavigationRole::Obstacle)
        {
            const std::array sources{a_context.text("Box", "直方体"), a_context.text("Static mesh", "静的メッシュ"),
                                     a_context.text("Terrain mesh", "地形メッシュ"),
                                     a_context.text("Collider", "コライダー")};
            int source = static_cast<int>(settings.source);
            draw_inspector_field_label(a_context.text("Geometry", "生成元"));
            changed |= ImGui::Combo("##NavSource", &source, sources.data(), int(sources.size()));
            settings.source = static_cast<NavigationSource>(source);
            if (settings.source == NavigationSource::Box)
            {
                auto &extent = settings.halfExtents;
                float values[]{extent.x, extent.y, extent.z};
                draw_inspector_field_label(a_context.text("Half extents", "半サイズ"));
                changed |= ImGui::DragFloat3("##NavExtent", values, 0.01f, 0.001f, 10000.0f, "%.3f",
                                             ImGuiSliderFlags_AlwaysClamp);
                extent = {values[0], values[1], values[2]};
            }
            else if (settings.source == NavigationSource::Collider && !a_object.collider)
            {
                ImGui::TextWrapped("%s", a_context.text("Add a collider to this object.",
                                                        "このオブジェクトにコライダーを追加してください。"));
            }
            else if (settings.source != NavigationSource::Collider && !a_object.mesh)
            {
                ImGui::TextWrapped("%s", a_context.text("Assign a static model to this object.",
                                                        "このオブジェクトに静的モデルを割り当ててください。"));
            }
        }
        else
        {
            if (settings.role == NavigationRole::Agent)
            {
                field(a_context.text("Radius", "半径"), "##NavRadius", settings.radius, 0.05f, 10);
                field(a_context.text("Height", "身長"), "##NavHeight", settings.height, 0.15f, 10);
                settings.maxStep = (std::min)(settings.maxStep, settings.height - 0.001f);
                field(a_context.text("Max step", "最大段差"), "##NavStep", settings.maxStep, 0,
                      settings.height - 0.001f);
                field(a_context.text("Max slope", "最大傾斜角"), "##NavSlope", settings.maxSlope, 0, 89.9f);
                field(a_context.text("Speed", "速度"), "##NavSpeed", settings.speed, 0.001f, 100);
                draw_inspector_field_label(a_context.text("Move on start", "開始時に移動"));
                changed |= ImGui::Checkbox("##NavMove", &settings.moveOnStart);
            }
            else
            {
                const std::array kinds{a_context.text("Jump", "ジャンプ"), a_context.text("Ladder", "はしご"),
                                       a_context.text("Door", "ドア")};
                int kind = static_cast<int>(settings.linkKind);
                draw_inspector_field_label(a_context.text("Link type", "リンクの種類"));
                changed |= ImGui::Combo("##NavLinkKind", &kind, kinds.data(), int(kinds.size()));
                settings.linkKind = static_cast<NavigationLinkKind>(kind);
                draw_inspector_field_label(a_context.text("Bidirectional", "双方向"));
                changed |= ImGui::Checkbox("##NavBothWays", &settings.bidirectional);
                field(a_context.text("Snap radius", "接続半径"), "##NavRadius", settings.radius, 0.05f, 10);
                ImGui::TextWrapped("%s",
                                   a_context.text("Starts at this object. The endpoint uses world coordinates.",
                                                  "始点はこのオブジェクトです。終点はワールド座標で指定します。"));
            }
            auto &goal = settings.destination;
            float xyz[]{goal.x, goal.y, goal.z};
            draw_inspector_field_label(settings.role == NavigationRole::Agent ? a_context.text("Destination", "目的地")
                                                                              : a_context.text("Endpoint", "終点"));
            changed |= ImGui::DragFloat3("##NavGoal", xyz, 0.05f);
            goal = {xyz[0], xyz[1], xyz[2]};
        }
        if (changed && settings.valid())
        {
            emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
            a_actions.back().componentValues = settings;
        }
    }
    ImGui::SeparatorText("NavMesh");
    if (!a_context.isEditingPrefab)
    {
        const auto profile = navigation_bake_profile(a_scene);
        ImGui::TextDisabled(a_context.text("Bake group %u   R %.2f / H %.2f", "ベイク対象 %u   半径 %.2f / 身長 %.2f"),
                            profile.connectionGroup, profile.radius, profile.height);
        const EditorDisabledScope disabled(!a_canEdit);
        if (ImGui::Button(a_context.text("Bake scene###BakeNav", "シーンをベイク###BakeNav")))
        {
            emit_editor_action(a_actions, EditorActionKind::BakeNavigation);
        }
        ImGui::SameLine();
        const EditorDisabledScope missing(a_scene.navigationBake.empty());
        if (ImGui::Button(a_context.text("Clear bake###ClearNavBake", "ベイクを消去###ClearNavBake")))
        {
            emit_editor_action(a_actions, EditorActionKind::ClearNavigationBake);
        }
    }
    if (ImGui::Button(a_context.text("Refresh preview###RefreshNav", "プレビューを更新###RefreshNav")))
    {
        a_state.navigationPreview.generated = false;
    }
    preview_navigation(a_state.navigationPreview, a_scene, a_object, a_revision, a_context);
}
} // namespace cue
