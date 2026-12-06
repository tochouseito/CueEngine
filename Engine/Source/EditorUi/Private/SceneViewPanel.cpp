#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <imgui_internal.h>
#include <ImGuizmo.h>

#include <Math/Quaternion.h>

namespace cue
{
namespace
{
/// @brief 進捗率のない処理を一行の高さに収め、経過時間で円弧を回転させる
void draw_activity_spinner()
{
    constexpr float k_turn = 2.0f * std::numbers::pi_v<float>;
    constexpr double k_period = 0.8;
    const auto position = ImGui::GetCursorScreenPos();
    const float size = ImGui::GetTextLineHeight();
    const ImVec2 center{position.x + size * 0.5f, position.y + size * 0.5f};
    const float angle = static_cast<float>(std::fmod(ImGui::GetTime(), k_period) / k_period) * k_turn;
    ImGui::Dummy({size, size});
    auto *drawList = ImGui::GetWindowDrawList();
    drawList->PathArcTo(center, size * 0.35f, angle, angle + k_turn * 0.7f);
    drawList->PathStroke(ImGui::GetColorU32(ImGuiCol_PlotHistogram), size * 0.12f);
}

/// @brief Hover 中の Camera 操作だけを所有要求へ変換し、ゲーム側の Camera / 入力は変更しない
void navigate_scene_view(const EditorUiContext &a_context, std::vector<EditorAction> &a_actions)
{
    if (!ImGui::IsWindowHovered() || ImGui::IsAnyItemActive() || (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled))
    {
        return;
    }

    constexpr float k_mouseSensitivity = 0.1f;
    constexpr float k_turnPerPixel = math::degrees_to_radians(k_mouseSensitivity);
    constexpr float k_pitchLimit = math::degrees_to_radians(89.0f);
    constexpr float k_wheelStep = 1.1f;
    const auto &io = ImGui::GetIO();
    auto camera = a_context.sceneViewCamera.value_or(a_context.sceneCameraTransform);
    // 押した Frame の差分を捨て、Drag の開始位置までの移動で Camera が跳ばないようにする
    const bool startsDrag = ImGui::IsMouseClicked(ImGuiMouseButton_Right) ||
                            ImGui::IsMouseClicked(ImGuiMouseButton_Middle);
    const auto delta = startsDrag ? ImVec2{} : io.MouseDelta;
    bool hasChanged = false;
    if (ImGui::IsMouseDown(ImGuiMouseButton_Right) && (delta.x != 0 || delta.y != 0))
    {
        const auto forward = math::rotate(camera.rotation, math::float3{0, 0, -1});
        if (const auto *axis = forward.try_value())
        {
            // 旧 DebugCamera の見回し方向を、前方が -Z の CueEngine の Camera に合わせる
            const float horizontal = std::hypot(axis->x, axis->z);
            const float pitch = std::clamp(std::atan2(axis->y, horizontal) - delta.y * k_turnPerPixel,
                                           -k_pitchLimit, k_pitchLimit);
            float yaw = std::atan2(-axis->x, -axis->z);
            if (horizontal < 0.00001f)
            {
                // 真上・真下から開始するときは、Camera の右軸から水平角を復元する
                const auto right = math::rotate(camera.rotation, math::float3{1, 0, 0});
                if (const auto *rightAxis = right.try_value())
                {
                    yaw = std::atan2(-rightAxis->z, rightAxis->x);
                }
            }
            auto rotation = math::rotation_euler_xyz(math::float3{pitch, yaw - delta.x * k_turnPerPixel, 0});
            if (rotation.has_value())
            {
                camera.rotation = rotation.take_value();
                hasChanged = true;
            }
        }
    }
    math::float3 movement{0, 0, -io.MouseWheel * k_wheelStep};
    if (ImGui::IsMouseDown(ImGuiMouseButton_Middle))
    {
        movement.x = -delta.x * k_mouseSensitivity;
        movement.y = delta.y * k_mouseSensitivity;
    }
    if (movement != math::float3{})
    {
        auto rotated = math::rotate(camera.rotation, movement);
        if (rotated.has_value())
        {
            camera.position = camera.position + *rotated.try_value();
            hasChanged = true;
        }
    }
    if (hasChanged && camera.to_matrix().has_value())
    {
        emit_editor_action(a_actions, EditorActionKind::SetSceneViewCamera, {}, camera);
    }
}

/// @brief Dock されていない場合も両方の View を並べて表示できる初期位置を決める
void set_view_panel_position(const EditorUiContext &a_context, bool a_isGameView)
{
    const auto *viewport = ImGui::GetMainViewport();
    const float width = (std::max)(a_context.displayWidth, 1.0f);
    const float height = (std::max)(a_context.displayHeight, 1.0f);
    const float left = (std::min)(240.0f, width * 0.22f);
    const float right = (std::min)(300.0f, width * 0.27f);
    const float top = editor_panel_top();
    const float centerWidth = (std::max)(width - left - right, 128.0f);
    const float panelWidth = a_context.gameTextureId ? centerWidth * 0.5f : centerWidth;
    const float x = viewport->WorkPos.x + left + (a_isGameView ? panelWidth : 0.0f);
    set_initial_panel(x, top, panelWidth,
                      (std::max)(height - (top - viewport->Pos.y) - 32 - a_context.reservedBottomHeight, 64.0f));
}

/// @brief 描画先と同じ Aspect で表示し、完全に Clip された画像は描画要求から外す
bool draw_view_image(const EditorUiContext &a_context, std::uint64_t a_textureId)
{
    const auto available = ImGui::GetContentRegionAvail();
    if (available.x <= 0 || available.y <= 0)
    {
        return false;
    }
    const float aspect = (std::max)(a_context.displayWidth, 1.0f) / (std::max)(a_context.displayHeight, 1.0f);
    ImVec2 size{available.x, available.x / aspect};
    if (size.y > available.y)
    {
        size = {available.y * aspect, available.y};
    }
    const auto cursor = ImGui::GetCursorPos();
    ImGui::SetCursorPos({cursor.x + (available.x - size.x) * 0.5f, cursor.y + (available.y - size.y) * 0.5f});
    ImGui::Image(ImTextureRef(static_cast<ImTextureID>(a_textureId)), size);
    return ImGui::IsItemVisible();
}

/// @brief Texture に表示した Camera の Clip 座標から、画像内の Screen 座標を求める
[[nodiscard]] std::optional<ImVec2> project_overlay(const math::float3 &a_world, const math::float4x4 &a_viewProjection,
                                                  ImVec2 a_min, ImVec2 a_max)
{
    const auto clip = math::float4{a_world.x, a_world.y, a_world.z, 1.0f} * a_viewProjection;
    if (!math::is_finite(clip) || clip.w <= 0.0001f || clip.z < 0.0f || clip.z > clip.w ||
        std::abs(clip.x) > clip.w || std::abs(clip.y) > clip.w)
    {
        return std::nullopt;
    }
    return ImVec2{a_min.x + (0.5f + 0.5f * clip.x / clip.w) * (a_max.x - a_min.x),
                  a_min.y + (0.5f - 0.5f * clip.y / clip.w) * (a_max.y - a_min.y)};
}

/// @brief ImGuizmo に渡す 16 Float を、Engine の行列の行順に連続領域へ並べる
[[nodiscard]] std::array<float, 16> gizmo_matrix_values(const math::float4x4 &a_matrix)
{
    std::array<float, 16> result{};
    for (std::size_t row = 0; row < a_matrix.values.size(); ++row)
    {
        std::ranges::copy(a_matrix.values[row], result.data() + row * 4);
    }
    return result;
}

/// @brief 混在 Scale の親子階層でも、操作で使った成分だけを保存用 Local TRS に戻す
[[nodiscard]] std::optional<math::floatTransform> apply_gizmo_matrix(
    const EditorSceneViewSelection &a_selection, const EditorUiState &a_state, const std::array<float, 16> &a_matrix)
{
    using Mode = EditorUiState::SceneGizmoMode;
    auto local = a_selection.local;
    if (a_state.sceneGizmoMode == Mode::Translate)
    {
        auto parentBasis = a_selection.parentWorld;
        const auto &parentPosition = parentBasis.values[3];
        const math::float4 offset{a_matrix[12] - parentPosition[0], a_matrix[13] - parentPosition[1],
                                  a_matrix[14] - parentPosition[2], 0.0f};
        parentBasis.values[3] = {0.0f, 0.0f, 0.0f, 1.0f};
        const auto inverse = math::inverse(parentBasis);
        if (!inverse.has_value())
        {
            return std::nullopt;
        }
        const auto position = offset * *inverse.try_value();
        local.position = {position.x, position.y, position.z};
    }
    else if (a_state.sceneGizmoMode == Mode::Rotate)
    {
        math::float4x4 world = {};
        for (std::size_t row = 0; row < world.values.size(); ++row)
        {
            std::copy_n(a_matrix.data() + row * 4, 4, world.values[row].begin());
        }
        const auto rotated = math::decompose_transform(world);
        const auto oldLocalRotation = math::normalize(a_selection.local.rotation);
        if (!rotated.has_value() || !oldLocalRotation.has_value())
        {
            return std::nullopt;
        }
        const auto parent = a_selection.worldRotation * math::conjugate(*oldLocalRotation.try_value());
        auto rotation = math::normalize(math::conjugate(parent) * rotated.try_value()->rotation);
        if (!rotation.has_value())
        {
            return std::nullopt;
        }
        local.rotation = rotation.take_value();
    }
    else
    {
        // Gizmo の単位 Scale から求めた倍率を Drag 開始時の符号付き Local Scale に掛ける
        local.scale = {a_state.gizmoStartScale.x * std::hypot(a_matrix[0], a_matrix[1], a_matrix[2]),
                       a_state.gizmoStartScale.y * std::hypot(a_matrix[4], a_matrix[5], a_matrix[6]),
                       a_state.gizmoStartScale.z * std::hypot(a_matrix[8], a_matrix[9], a_matrix[10])};
    }
    return local.to_matrix().has_value() ? std::optional{local} : std::nullopt;
}

/// @brief Scene View の表示切替と、選択中 Object に適用する操作を選ぶ
void draw_scene_gizmo_toolbar(const EditorUiContext &a_context, EditorUiState &a_state)
{
    using Mode = EditorUiState::SceneGizmoMode;
    ImGui::Checkbox(a_context.text("Gizmos###SceneGizmos", "ギズモ###SceneGizmos"), &a_state.showSceneGizmos);
    ImGui::SameLine();
    ImGui::Checkbox(a_context.text("Wireframe###SceneWireframe", "ワイヤーフレーム###SceneWireframe"),
                    &a_state.isSceneWireframe);
    if (!a_state.showSceneGizmos || !a_context.sceneViewSelection || a_context.isPlaying)
    {
        return;
    }
    const EditorDisabledScope disabled(a_context.isPlayBusy || !a_state.gizmoObjectId.empty());
    const auto modeButton = [&](const char *a_label, Mode a_mode, const char *a_shortcut)
    {
        if (ImGui::RadioButton(a_label, a_state.sceneGizmoMode == a_mode))
        {
            a_state.sceneGizmoMode = a_mode;
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
        {
            ImGui::SetTooltip("%s", a_shortcut);
        }
    };
    modeButton(a_context.text("Move###GizmoMove", "移動###GizmoMove"), Mode::Translate, "W");
    ImGui::SameLine();
    modeButton(a_context.text("Rotate###GizmoRotate", "回転###GizmoRotate"), Mode::Rotate, "E");
    ImGui::SameLine();
    modeButton(a_context.text("Scale###GizmoScale", "拡縮###GizmoScale"), Mode::Scale, "R");

    // ImGuizmo の Scale は常に Local 軸に沿う。移動・回転へ戻すと直前の設定を使う
    const bool isScaling = a_state.sceneGizmoMode == Mode::Scale;
    const EditorDisabledScope localOnly(isScaling);
    if (ImGui::RadioButton("World", !isScaling && !a_state.isSceneGizmoLocal))
    {
        a_state.isSceneGizmoLocal = false;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Local", isScaling || a_state.isSceneGizmoLocal))
    {
        a_state.isSceneGizmoLocal = true;
    }
}

/// @brief 選択名と Camera を表示し、ポインターの下にある最前面のアイコンを返す
[[nodiscard]] std::string_view draw_scene_markers(const EditorUiContext &a_context, ImDrawList &a_drawList,
                                                 ImVec2 a_min, ImVec2 a_max)
{
    const auto &camera = *a_context.sceneViewDebugCamera;
    const auto viewProjection = camera.view * camera.projection;
    std::string_view hit;
    for (const auto &marker : a_context.sceneViewCameraMarkers)
    {
        if (const auto point = project_overlay(marker.position, viewProjection, a_min, a_max))
        {
            const auto icon = editor_icon::k_camera;
            const ImVec2 size = ImGui::CalcTextSize(icon.data(), icon.data() + icon.size());
            const ImVec2 anchor{point->x - size.x * 0.5f, point->y - size.y * 0.5f};
            const ImRect iconRect{{anchor.x - 2.0f, anchor.y - 1.0f}, {anchor.x + size.x + 2.0f, anchor.y + size.y}};
            a_drawList.AddRectFilled(iconRect.Min, iconRect.Max, IM_COL32(15, 20, 28, 205), 3.0f);
            a_drawList.AddText(anchor, IM_COL32(129, 217, 247, 255), icon.data(), icon.data() + icon.size());
            if (iconRect.Contains(ImGui::GetIO().MousePos))
            {
                hit = marker.objectId;
            }
        }
    }
    if (a_context.sceneViewSelection && !a_context.sceneViewSelection->name.empty())
    {
        const auto &selection = *a_context.sceneViewSelection;
        const auto &translation = selection.world.values[3];
        if (const auto point = project_overlay({translation[0], translation[1], translation[2]}, viewProjection,
                                               a_min, a_max))
        {
            const auto name = selection.name;
            const ImVec2 size = ImGui::CalcTextSize(name.data(), name.data() + name.size());
            const ImVec2 anchor{point->x + 12.0f, point->y - size.y - 8.0f};
            a_drawList.AddRectFilled({anchor.x - 4.0f, anchor.y - 1.0f}, {anchor.x + size.x + 4.0f, anchor.y + size.y},
                                     IM_COL32(15, 20, 28, 225), 3.0f);
            a_drawList.AddText(anchor, IM_COL32(255, 220, 135, 255), name.data(), name.data() + name.size());
        }
    }
    return hit;
}

/// @brief 実際の操作は Camera 操作も抑止し、ハンドルの Hover は選択だけを抑止する
struct SceneGizmoUse final
{
    bool isManipulating = false;
    bool isOver = false;
};

/// @brief ImGuizmo の操作期間を一回の Begin / Preview / Commit にまとめる
[[nodiscard]] SceneGizmoUse manipulate_scene_object(const EditorUiContext &a_context, EditorUiState &a_state,
                                                    std::vector<EditorAction> &a_actions, ImDrawList &a_drawList,
                                                    ImVec2 a_min, ImVec2 a_max)
{
    if (!a_context.sceneViewSelection || a_context.sceneViewSelection->objectId.empty() ||
        a_context.isPlaying || a_context.isPlayBusy)
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
        return {};
    }
    const auto &selected = *a_context.sceneViewSelection;
    const bool isEditing = !a_state.gizmoObjectId.empty();
    if (isEditing && selected.objectId != a_state.gizmoObjectId)
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
        return {true, false};
    }
    if (isEditing && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CancelTransformEdit);
        return {true, false};
    }
    if (isEditing)
    {
        ImGui::KeepAliveID(a_state.gizmoActiveId);
    }

    using Mode = EditorUiState::SceneGizmoMode;
    const bool isCameraMoving = ImGui::IsMouseDown(ImGuiMouseButton_Right) ||
                                ImGui::IsMouseDown(ImGuiMouseButton_Middle);
    if (!isEditing && !isCameraMoving && ImGui::IsItemHovered() && !ImGui::IsAnyItemActive() &&
        !ImGui::GetIO().WantTextInput && !ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt)
    {
        if (ImGui::IsKeyPressed(ImGuiKey_W, false))
        {
            a_state.sceneGizmoMode = Mode::Translate;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_E, false))
        {
            a_state.sceneGizmoMode = Mode::Rotate;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_R, false))
        {
            a_state.sceneGizmoMode = Mode::Scale;
        }
    }
    ImGuizmo::SetImGuiContext(ImGui::GetCurrentContext());
    if (a_state.shouldReleaseGizmo)
    {
        ImGuizmo::Enable(false);
        a_state.shouldReleaseGizmo = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    }
    const auto &position = selected.world.values[3];
    math::floatTransform pose{{position[0], position[1], position[2]}, selected.worldRotation};
    auto world = pose.to_matrix();
    if (!world.has_value())
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
        return {isEditing, false};
    }
    const auto &camera = *a_context.sceneViewDebugCamera;
    // ImGuizmo は Camera 空間の +Z で深度方向を判定する。投影結果は同じまま基底を反転する
    const auto flipZ = math::scale_matrix(math::float3{1.0f, 1.0f, -1.0f});
    const auto view = gizmo_matrix_values(camera.view * flipZ);
    const auto projection = gizmo_matrix_values(flipZ * camera.projection);
    auto model = gizmo_matrix_values(*world.try_value());
    const bool isImageClick = !ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsItemHovered();
    ImGuizmo::Enable(isEditing || (!a_state.shouldReleaseGizmo && !a_state.hasEdit &&
                                  !ImGui::IsAnyItemActive() && !isCameraMoving && isImageClick));
    ImGuizmo::SetOrthographic(false);
    ImGuizmo::SetDrawlist(&a_drawList);
    ImGuizmo::SetRect(a_min.x, a_min.y, a_max.x - a_min.x, a_max.y - a_min.y);
    ImGuizmo::PushID(selected.objectId.data(), selected.objectId.data() + selected.objectId.size());
    struct GizmoIdScope final
    {
        /// @brief Action 確保の失敗でも ImGuizmo の ID Stack を復元する
        ~GizmoIdScope() { ImGuizmo::PopID(); }
    } gizmoId;
    const auto operation = a_state.sceneGizmoMode == Mode::Translate ? ImGuizmo::TRANSLATE
                           : a_state.sceneGizmoMode == Mode::Rotate  ? ImGuizmo::ROTATE
                                                                   : ImGuizmo::SCALE;
    const auto mode = a_state.isSceneGizmoLocal ? ImGuizmo::LOCAL : ImGuizmo::WORLD;
    const bool changed = ImGuizmo::Manipulate(view.data(), projection.data(), operation, mode, model.data());
    // Widget は別 Window で Mouse Release を処理しない場合があるため、UI 側でも確定を判定する
    const bool isUsing = ImGuizmo::IsUsing() && ImGui::IsMouseDown(ImGuiMouseButton_Left);
    if (!isEditing && (isUsing || changed))
    {
        emit_editor_action(a_actions, EditorActionKind::BeginTransformEdit, selected.objectId);
        a_state.gizmoObjectId = selected.objectId;
        a_state.gizmoStartScale = selected.local.scale;
        // Image と ImGuizmo 自体は Active ID を取らないため、未 Dock の Window が Drag されないようにする
        a_state.gizmoActiveId = ImGui::GetID("##SceneGizmoDrag");
        ImGui::SetActiveID(a_state.gizmoActiveId, ImGui::GetCurrentWindow());
        ImGui::KeepAliveID(a_state.gizmoActiveId);
    }
    if (changed && !a_state.gizmoObjectId.empty())
    {
        if (const auto local = apply_gizmo_matrix(selected, a_state, model))
        {
            emit_editor_action(a_actions, EditorActionKind::PreviewTransform, selected.objectId, *local);
        }
    }
    if (!isUsing)
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
    }
    return {isUsing || isEditing || changed, ImGuizmo::IsOver(operation)};
}

/// @brief 押下中の画像入力を手放し、他の Item がすでに得た Active ID は保護する
void clear_scene_pick(EditorUiState::ScenePickInput &a_pick)
{
    if (a_pick.activeId != 0 && ImGui::GetActiveID() == a_pick.activeId)
    {
        ImGui::ClearActiveID();
    }
    a_pick.activeId = 0;
    a_pick.cameraObjectId.clear();
}

/// @brief 画像内の短いクリックだけを選択へ変換する。押下中は Panel の移動を抑える
void pick_scene_object(EditorUiState &a_state, std::vector<EditorAction> &a_actions, const ImRect &a_image,
                       bool a_isImageHovered, bool a_isBlocked, std::string_view a_hoveredCamera)
{
    auto &pick = a_state.scenePick;
    constexpr auto button = ImGuiMouseButton_Left;
    if (a_isBlocked || (pick.activeId && ImGui::GetActiveID() != pick.activeId))
    {
        clear_scene_pick(pick);
        return;
    }
    if (!pick.activeId)
    {
        if (a_isImageHovered && ImGui::IsMouseClicked(button) && !ImGui::IsAnyItemActive())
        {
            pick.cameraObjectId = a_hoveredCamera;
            pick.activeId = ImGui::GetID("##SceneViewPick");
            ImGui::SetActiveID(pick.activeId, ImGui::GetCurrentWindow());
            ImGui::KeepAliveID(pick.activeId);
        }
        return;
    }
    if (ImGui::IsMouseDown(button))
    {
        ImGui::KeepAliveID(pick.activeId);
        return;
    }

    const auto &io = ImGui::GetIO();
    const auto mouse = io.MousePos;
    const auto start = io.MouseClickedPos[button];
    const float dx = mouse.x - start.x;
    const float dy = mouse.y - start.y;
    // 解放と同じ Frame に動いた距離も、押下中の最大距離と合わせて確認する
    const bool isClick = ImGui::IsMouseReleased(button) && a_isImageHovered &&
                         dx * dx + dy * dy <= io.MouseDragThreshold * io.MouseDragThreshold &&
                         !ImGui::IsMouseDragPastThreshold(button) && pick.cameraObjectId == a_hoveredCamera;
    clear_scene_pick(pick);
    if (!isClick)
    {
        return;
    }
    finish_transform_input(a_state, a_actions);
    if (!a_hoveredCamera.empty())
    {
        emit_editor_action(a_actions, EditorActionKind::SelectObject, a_hoveredCamera);
        return;
    }
    EditorAction action;
    action.kind = EditorActionKind::PickSceneObject;
    action.scenePickNdc = {2.0f * (mouse.x - a_image.Min.x) / a_image.GetWidth() - 1.0f,
                           1.0f - 2.0f * (mouse.y - a_image.Min.y) / a_image.GetHeight()};
    a_actions.push_back(std::move(action));
}
} // namespace

void finish_scene_gizmo(EditorUiState &a_state, std::vector<EditorAction> &a_actions, EditorActionKind a_kind)
{
    if (a_state.gizmoObjectId.empty())
    {
        return;
    }
    emit_editor_action(a_actions, a_kind, a_state.gizmoObjectId);
    a_state.gizmoObjectId.clear();
    if (ImGui::GetActiveID() == a_state.gizmoActiveId)
    {
        ImGui::ClearActiveID();
    }
    a_state.gizmoActiveId = 0;
    a_state.shouldReleaseGizmo = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    a_state.needsSync = true;
    ImGuizmo::Enable(false);
}

bool draw_scene_view(const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions,
                     bool a_isInputBlocked)
{
    a_isInputBlocked = a_isInputBlocked || a_context.isBuildConfirmationRequested;
    set_view_panel_position(a_context, false);
    PanelScope panel(a_context.text("Scene View##EditorSceneView", "シーンビュー###Scene View##EditorSceneView"),
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoScrollbar);
    if (!panel.is_visible())
    {
        clear_scene_pick(a_state.scenePick);
        if (!a_isInputBlocked)
        {
            finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
        }
        return false;
    }
    if (!a_context.isProjectOpen)
    {
        clear_scene_pick(a_state.scenePick);
        if (!a_isInputBlocked)
        {
            finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
        }
        ImGui::TextUnformatted(a_context.text("Open a project from File > Open Project...",
                                              "「ファイル」→「プロジェクトを開く...」から開いてください。"));
        return false;
    }
    if (!a_context.isSceneViewEnabled || a_context.sceneTextureId == 0)
    {
        clear_scene_pick(a_state.scenePick);
        if (!a_isInputBlocked)
        {
            finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
        }
        ImGui::TextUnformatted(a_context.text("Scene View unavailable.", "シーンビューを利用できません。"));
        return false;
    }
    draw_scene_gizmo_toolbar(a_context, a_state);
    const bool isVisible = draw_view_image(a_context, a_context.sceneTextureId);
    const ImRect image{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    const bool isImageHovered = isVisible && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    SceneGizmoUse gizmo;
    std::string_view hoveredCamera;
    if (isVisible && a_state.showSceneGizmos && a_context.sceneViewDebugCamera)
    {
        auto &drawList = *ImGui::GetWindowDrawList();
        drawList.PushClipRect(image.Min, image.Max, true);
        struct ClipScope final
        {
            ImDrawList &drawList;
            /// @brief Action 確保の失敗でも Scene View の Clip を復元する
            ~ClipScope() { drawList.PopClipRect(); }
        } clip{drawList};
        hoveredCamera = draw_scene_markers(a_context, drawList, image.Min, image.Max);
        if (!a_isInputBlocked)
        {
            gizmo = manipulate_scene_object(a_context, a_state, a_actions, drawList, image.Min, image.Max);
        }
    }
    else if (!a_isInputBlocked)
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
    }
    const bool isCameraInput = ImGui::IsMouseDown(ImGuiMouseButton_Right) ||
                               ImGui::IsMouseDown(ImGuiMouseButton_Middle) ||
                               ImGui::IsMouseReleased(ImGuiMouseButton_Right) ||
                               ImGui::IsMouseReleased(ImGuiMouseButton_Middle) || ImGui::GetIO().MouseWheel != 0.0f;
    pick_scene_object(a_state, a_actions, image, isImageHovered,
                      !isVisible || a_isInputBlocked || a_context.isPlayBusy || gizmo.isManipulating || gizmo.isOver ||
                          isCameraInput || ImGui::IsKeyPressed(ImGuiKey_Escape, false),
                      hoveredCamera);
    if (isVisible && !a_isInputBlocked && !gizmo.isManipulating && ImGui::IsItemHovered())
    {
        navigate_scene_view(a_context, a_actions);
    }
    return isVisible;
}

bool draw_game_view(const EditorUiContext &a_context, bool a_focusOnPlay, bool &a_inputCaptured)
{
    set_view_panel_position(a_context, true);
    if (a_focusOnPlay)
    {
        ImGui::SetNextWindowFocus();
    }
    PanelScope panel(a_context.text("Game View##EditorGameView", "ゲームビュー###Game View##EditorGameView"),
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoScrollbar |
                         (a_context.isPlaying ? ImGuiWindowFlags_NoNavInputs : 0));
    if (!panel.is_visible())
    {
        return false;
    }
    if (!a_context.isProjectOpen)
    {
        ImGui::TextUnformatted(a_context.text("Open a project from File > Open Project...",
                                              "「ファイル」→「プロジェクトを開く...」から開いてください。"));
        return false;
    }
    if (!a_context.isSceneViewEnabled)
    {
        ImGui::TextUnformatted(a_context.text("Game View unavailable.", "ゲームビューを利用できません。"));
        return false;
    }
    if (a_context.isPlaying)
    {
        ImGui::TextUnformatted(a_context.script.isWaitingForDebugger
                                   ? a_context.text("Waiting for debugger", "デバッガーの接続待ち")
                               : a_context.isPlayBusy ? a_context.text("Play transition...", "再生状態を切り替え中...")
                                                      : a_context.text("Playing", "再生中"));
        ImGui::TextDisabled(a_context.text("Click the image to send game input.",
                                           "画像をクリックするとゲームに入力できます。"));
    }
    const bool isVisible = draw_view_image(a_context, a_context.gameTextureId);
    if (isVisible && a_context.isPlaying && !a_context.isPlayBusy && ImGui::IsItemHovered() &&
        !ImGui::IsAnyItemActive())
    {
        // Image は Active ID を持たないため、クリックで Game View に明示的に Focus を移す
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            ImGui::SetWindowFocus();
        }
        a_inputCaptured = ImGui::IsWindowFocused();
    }
    return isVisible;
}

void draw_editor_status(const SceneDocument *a_document, const EditorUiContext &a_context, EditorUiState &a_state)
{
    const auto *viewport = ImGui::GetMainViewport();
    const float height = ImGui::GetFrameHeight() + 6;
    ImGui::SetNextWindowPos({viewport->Pos.x, viewport->Pos.y + a_context.displayHeight - height});
    ImGui::SetNextWindowSize({(std::max)(a_context.displayWidth, 1.0f), height});
    PanelScope panel("Status##EditorStatus", ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking |
                                                 ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollWithMouse);
    if (!panel.is_visible())
        return;
    const bool isBusy = a_context.build.isBuilding || a_context.script.isBusy || a_context.isPlayBusy;
    auto activity = a_context.build.isBuilding ? a_context.build.statusText : a_context.script.statusText;
    if (isBusy && activity.empty())
        activity = a_context.isPlayBusy ? a_context.text("Starting Play...", "再生を開始中...")
                                        : a_context.text("Working...", "処理中...");
    const bool hasError = !a_context.errorText.empty();
    const auto message = hasError ? a_context.errorText : (isBusy ? activity : a_context.noticeText);
    if (message.empty())
    {
        ImGui::TextUnformatted(!a_document || !a_context.isProjectOpen
                                   ? a_context.text("No project open", "プロジェクト未選択")
                               : a_document->is_dirty() ? a_context.text("Unsaved changes", "未保存の変更あり")
                                                        : a_context.text("Ready", "準備完了"));
        return;
    }
    // 長いメッセージでもボタンを表示し、クリップボードには省略前の全文を渡す
    if (ImGui::SmallButton(a_context.text("Copy", "コピー###Copy")))
    {
        const std::string text(message);
        ImGui::SetClipboardText(text.c_str());
    }
    ImGui::SameLine();
    if (a_context.isProjectOpen)
    {
        const auto label = editor_icon_label(editor_icon::k_log, a_context.text("Log###StatusLog", "ログ###StatusLog"));
        if (ImGui::SmallButton(label.c_str()))
        {
            a_state.isLogVisible = true;
            a_state.shouldFocusLog = true;
        }
        ImGui::SameLine();
    }
    if (isBusy)
    {
        draw_activity_spinner();
        ImGui::SameLine();
        // 作業中のエラーもコピーできるよう、段階名とエラーメッセージを併記する
        if (hasError)
        {
            ImGui::TextUnformatted(activity.data(), activity.data() + activity.size());
            ImGui::SameLine();
        }
    }
    if (hasError)
        ImGui::PushStyleColor(ImGuiCol_Text, {1.0f, 0.45f, 0.4f, 1.0f});
    ImGui::TextUnformatted(message.data(), message.data() + message.size());
    if (hasError)
        ImGui::PopStyleColor();
}

void draw_editor_log(const EditorUiContext &a_context, EditorUiState &a_state)
{
    if (!a_context.isProjectOpen || !a_state.isLogVisible)
        return;
    const auto *viewport = ImGui::GetMainViewport();
    const float width = (std::max)(a_context.displayWidth, 1.0f);
    const float left = (std::min)(240.0f, width * 0.25f);
    const float height = a_context.reservedBottomHeight;
    const float top = viewport->Pos.y + a_context.displayHeight - ImGui::GetFrameHeight() - 6 - height;
    set_initial_panel(viewport->Pos.x + left, top, width - left, height);
    if (a_state.shouldFocusLog)
    {
        ImGui::SetNextWindowFocus();
        a_state.shouldFocusLog = false;
    }
    PanelScope panel(a_context.text("Log###EditorLog", "ログ###EditorLog"));
    if (!panel.is_visible())
        return;

    // Host の最新メッセージを表示し、下端に収まらない内容も読み返せるようにする
    const auto show = [](const char *a_label, std::string_view a_value)
    {
        if (a_value.empty())
            return;
        ImGui::SeparatorText(a_label);
        ImGui::PushTextWrapPos();
        ImGui::TextUnformatted(a_value.data(), a_value.data() + a_value.size());
        ImGui::PopTextWrapPos();
    };
    show(a_context.text("Error", "エラー"), a_context.errorText);
    show(a_context.text("Notice", "通知"), a_context.noticeText);
    show(a_context.text("Script", "スクリプト"), a_context.script.statusText);
    show(a_context.text("Build", "ビルド"), a_context.build.statusText);
    if (a_context.script.isWaitingForDebugger)
        ImGui::Text(a_context.text("Waiting for debugger (PID %u)", "デバッガーの接続待ち (PID %u)"),
                    static_cast<unsigned>(a_context.script.processId));
}
} // namespace cue
