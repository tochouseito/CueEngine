#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <imgui_internal.h>
#include <ImGuizmo.h>

#include <Foundation/GamePointer.h>
#include <Math/Curves.h>
#include <Math/Quaternion.h>
#include <Math/Scalar.h>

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
    const float aspect = (std::max)(a_context.displayWidth, 1.0f) / (std::max)(a_context.displayHeight, 1.0f);
    return draw_editor_view_image(a_textureId, aspect);
}

/// @brief 透視除算が可能な Clip 座標を Scene View の画像内座標へ移す
[[nodiscard]] ImVec2 overlay_position(const math::float4 &a_clip, ImVec2 a_min, ImVec2 a_max)
{
    return {a_min.x + (0.5f + 0.5f * a_clip.x / a_clip.w) * (a_max.x - a_min.x),
            a_min.y + (0.5f - 0.5f * a_clip.y / a_clip.w) * (a_max.y - a_min.y)};
}

/// @brief World の点を投影する。画像端で切り取って描く図形は左右上下の範囲外も許容する
[[nodiscard]] std::optional<ImVec2> project_overlay(const math::float3 &a_world, const math::float4x4 &a_viewProjection,
                                                   ImVec2 a_min, ImVec2 a_max, bool a_clipToImage = true)
{
    const auto clip = math::float4{a_world.x, a_world.y, a_world.z, 1.0f} * a_viewProjection;
    if (!math::is_finite(clip) || clip.w <= 0.0001f || clip.z < 0.0f || clip.z > clip.w ||
        (a_clipToImage && (std::abs(clip.x) > clip.w || std::abs(clip.y) > clip.w)))
    {
        return std::nullopt;
    }
    return overlay_position(clip, a_min, a_max);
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
    const EditorSceneViewSelection &a_selection, const EditorUiState &a_state, const std::array<float, 16> &a_matrix,
    float a_scaleStep)
{
    using Mode = EditorUiState::SceneGizmoMode;
    auto local = a_selection.local;
    if (a_state.gizmo_mode() == Mode::Translate)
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
        // 操作していない軸の倍率は回転行列の丸め誤差を除いて 1。刻みが 1 を割り切れなくても原値を保つ
        const auto scaleAxis = [&](float a_start, std::size_t a_offset)
        {
            const float factor = std::hypot(a_matrix[a_offset], a_matrix[a_offset + 1], a_matrix[a_offset + 2]);
            if (math::nearly_equal(factor, 1.0f))
            {
                return a_start;
            }
            // Drag 中の丸めを累積させず、開始時の符号付き Local Scale に倍率を掛ける
            if (a_scaleStep > 0.0f)
            {
                constexpr float k_minFactor = 0.001f;
                return a_start * (std::max)(k_minFactor, std::round(factor / a_scaleStep) * a_scaleStep);
            }
            return a_start * factor;
        };
        const auto &start = a_state.gizmoStartScale;
        local.scale = {scaleAxis(start.x, 0), scaleAxis(start.y, 4), scaleAxis(start.z, 8)};
    }
    return local.to_matrix().has_value() ? std::optional{local} : std::nullopt;
}

constexpr ImVec2 k_toolbarPadding{7.0f, 5.0f};
constexpr float k_toolbarInset = 7.0f;

/// @brief 行の幅の計測と実際の Widget で同じ Label を使う
struct SceneToolbarLabels final
{
    std::array<const char *, 3> display;
    std::array<const char *, 3> transform;
    std::array<const char *, 3> axes{"World", "Local", "Snap###GizmoSnap"};
};

/// @brief Checkbox と RadioButton の表示幅を求める。Label の内部 ID は計測に含めない
[[nodiscard]] float toolbar_control_width(const char *a_label)
{
    return ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize(a_label, nullptr, true).x;
}

/// @brief 行の幅を超えた Widget を次の行に回す。計測と描画で同じ位置決めを使う
template <typename Draw>
int toolbar_row(std::span<const char *const> a_labels, float a_width, Draw a_draw)
{
    float occupied = 0.0f;
    int rows = 1;
    for (std::size_t index = 0; index < a_labels.size(); ++index)
    {
        const float width = toolbar_control_width(a_labels[index]);
        const float spacing = ImGui::GetStyle().ItemSpacing.x;
        const bool sameLine = occupied > 0.0f && occupied + spacing + width <= a_width;
        if (occupied > 0.0f && !sameLine)
        {
            ++rows;
        }
        occupied = sameLine ? occupied + spacing + width : width;
        a_draw(index, sameLine);
    }
    return rows;
}

/// @brief 操作部を左上に収める。狭い画像では行を増やし、収まらない高さは画像端で Clip する
[[nodiscard]] std::optional<ImRect> toolbar_bounds(const ImRect &a_image, const SceneToolbarLabels &a_labels,
                                                  bool a_hasTransform, bool a_showSnap)
{
    const float availableWidth = a_image.GetWidth() - 2.0f * k_toolbarInset;
    const float availableHeight = a_image.GetHeight() - 2.0f * k_toolbarInset;
    if (availableWidth < 4.0f || availableHeight < 4.0f)
    {
        return std::nullopt;
    }
    const auto rowWidth = [](std::span<const char *const> a_labels)
    {
        float width = ImGui::GetStyle().ItemSpacing.x * static_cast<float>(a_labels.size() - 1);
        for (const auto *label : a_labels)
        {
            width += toolbar_control_width(label);
        }
        return width;
    };
    float desiredWidth = rowWidth(a_labels.display);
    if (a_hasTransform)
    {
        // 小さい Scene View で操作部が中央の軸に被らないよう、Snap のラベル位置に刻み幅を収める
        const auto extraWidth = a_showSnap ? (std::max)(0.0f, ImGui::GetFontSize() * 5.5f -
            ImGui::CalcTextSize(a_labels.axes.back(), nullptr, true).x) : 0.0f;
        desiredWidth = (std::max)({desiredWidth, rowWidth(a_labels.transform), rowWidth(a_labels.axes) + extraWidth});
    }
    const float width = (std::min)(availableWidth, std::ceil(desiredWidth) + 2.0f * k_toolbarPadding.x);
    const float contentWidth = width - 2.0f * k_toolbarPadding.x;
    const auto measure = [](std::size_t, bool) {};
    int rows = toolbar_row(a_labels.display, contentWidth, measure);
    if (a_hasTransform)
    {
        rows += toolbar_row(a_labels.transform, contentWidth, measure);
        rows += toolbar_row(a_labels.axes, contentWidth, measure);
    }
    const float height = (std::min)(availableHeight,
        2.0f * k_toolbarPadding.y + static_cast<float>(rows) * ImGui::GetFrameHeightWithSpacing() -
            ImGui::GetStyle().ItemSpacing.y);
    const ImVec2 min{a_image.Min.x + k_toolbarInset, a_image.Min.y + k_toolbarInset};
    return ImRect{min, {min.x + width, min.y + height}};
}

/// @brief Scene View 画像の上に、独立した入力領域として表示・操作の切替を置く
void draw_scene_gizmo_toolbar(const EditorUiContext &a_context, EditorUiState &a_state, const ImRect &a_bounds,
                              const SceneToolbarLabels &a_labels, bool a_hasTransform)
{
    using Mode = EditorUiState::SceneGizmoMode;
    ImGui::SetCursorScreenPos(a_bounds.Min);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(17, 23, 33, 224));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 5.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, k_toolbarPadding);
    const bool visible = ImGui::BeginChild("SceneViewTools", a_bounds.GetSize(), ImGuiChildFlags_AlwaysUseWindowPadding,
                                           ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                           ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings);
    struct ToolbarScope final
    {
        /// @brief 重ねた子 Window と、その描画用 Style を閉じる
        ~ToolbarScope()
        {
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor();
        }
    } toolbar;
    if (!visible)
    {
        return;
    }
    const float width = a_bounds.GetWidth() - 2.0f * k_toolbarPadding.x;
    const std::array displayValues{&a_state.showSceneGizmos, &a_state.isSceneWireframe, &a_state.showSceneBones};
    toolbar_row(a_labels.display, width, [&](std::size_t a_index, bool a_sameLine)
    {
        if (a_sameLine)
        {
            ImGui::SameLine();
        }
        ImGui::Checkbox(a_labels.display[a_index], displayValues[a_index]);
    });
    if (!a_hasTransform)
    {
        return;
    }
    const EditorDisabledScope disabled(a_context.isPlayBusy || !a_state.gizmoObjectId.empty());
    constexpr std::array modes{Mode::Translate, Mode::Rotate, Mode::Scale};
    constexpr std::array shortcuts{"W", "E", "R"};
    toolbar_row(a_labels.transform, width, [&](std::size_t a_index, bool a_sameLine)
    {
        if (a_sameLine)
        {
            ImGui::SameLine();
        }
        const EditorDisabledScope editingPath(a_state.spline.is_active());
        if (ImGui::RadioButton(a_labels.transform[a_index], a_state.gizmo_mode() == modes[a_index]))
        {
            a_state.sceneGizmoMode = modes[a_index];
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
        {
            ImGui::SetTooltip("%s", shortcuts[a_index]);
        }
    });

    // ImGuizmo の Scale は常に Local 軸に沿う。移動・回転へ戻すと直前の設定を使う
    const bool isScaling = a_state.gizmo_mode() == Mode::Scale;
    toolbar_row(a_labels.axes, width, [&](std::size_t a_index, bool a_sameLine)
    {
        if (a_sameLine)
        {
            ImGui::SameLine();
        }
        if (a_index == 2)
        {
            ImGui::Checkbox(a_state.snapGizmo ? "###GizmoSnap" : a_labels.axes[a_index], &a_state.snapGizmo);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
            {
                ImGui::SetTooltip("%s", a_context.text("Hold Ctrl to snap temporarily", "Ctrl で一時的にスナップ"));
            }
            return;
        }
        const EditorDisabledScope localOnly(isScaling);
        const bool local = a_index == 1;
        if (ImGui::RadioButton(a_labels.axes[a_index], local == (isScaling || a_state.isSceneGizmoLocal)))
        {
            a_state.isSceneGizmoLocal = local;
        }
    });
    if (a_state.snapGizmo && !ImGui::IsItemEdited())
    {
        ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
        const bool rotating = a_state.gizmo_mode() == Mode::Rotate;
        auto &step = a_state.snapIncrements[static_cast<std::size_t>(a_state.gizmo_mode())];
        float candidate = step;
        ImGui::SetNextItemWidth(-1);
        if (ImGui::DragFloat("##GizmoIncrement", &candidate, rotating ? 0.5f : 0.01f, 0.001f,
                             rotating ? 180.0f : 1000.0f, rotating ? "%g deg" : isScaling ? "%g x" : "%g m",
                             ImGuiSliderFlags_AlwaysClamp) && std::isfinite(candidate) && candidate > 0.0f)
        {
            step = candidate;
        }
    }
}

/// @brief 画角外の端点を Clip 空間で切り、画像に見える線分だけを返す
[[nodiscard]] std::optional<std::array<ImVec2, 2>> project_overlay_edge(const math::float3 &a_from,
                                                                        const math::float3 &a_to,
                                                                        const math::float4x4 &a_viewProjection,
                                                                        ImVec2 a_min, ImVec2 a_max)
{
    const auto from = math::float4{a_from.x, a_from.y, a_from.z, 1.0f} * a_viewProjection;
    const auto to = math::float4{a_to.x, a_to.y, a_to.z, 1.0f} * a_viewProjection;
    if (!math::is_finite(from) || !math::is_finite(to))
    {
        return std::nullopt;
    }
    const auto distances = [](const math::float4 &a_clip)
    {
        return std::array{a_clip.w - 0.0001f, a_clip.w + a_clip.x, a_clip.w - a_clip.x, a_clip.w + a_clip.y,
                          a_clip.w - a_clip.y, a_clip.z, a_clip.w - a_clip.z};
    };
    const auto fromDistances = distances(from);
    const auto toDistances = distances(to);
    float first = 0.0f;
    float last = 1.0f;
    for (std::size_t index = 0; index < fromDistances.size(); ++index)
    {
        const float start = fromDistances[index];
        const float end = toDistances[index];
        if (start < 0.0f && end < 0.0f)
        {
            return std::nullopt;
        }
        if (start < 0.0f)
        {
            first = (std::max)(first, start / (start - end));
        }
        else if (end < 0.0f)
        {
            last = (std::min)(last, start / (start - end));
        }
    }
    if (first > last)
    {
        return std::nullopt;
    }
    const auto start = from + (to - from) * first;
    const auto end = from + (to - from) * last;
    if (!math::is_finite(start) || !math::is_finite(end) || start.w <= 0.0f || end.w <= 0.0f)
    {
        return std::nullopt;
    }
    return std::array{overlay_position(start, a_min, a_max), overlay_position(end, a_min, a_max)};
}

/// @brief 線の近傍だけを拾うため、ポインターから線分への二乗距離を返す
[[nodiscard]] float camera_edge_distance_squared(ImVec2 a_point, std::span<const ImVec2, 2> a_segment)
{
    const ImVec2 offset{a_point.x - a_segment[0].x, a_point.y - a_segment[0].y};
    const ImVec2 edge{a_segment[1].x - a_segment[0].x, a_segment[1].y - a_segment[0].y};
    const float lengthSquared = edge.x * edge.x + edge.y * edge.y;
    const float position = lengthSquared > 0.0f
                               ? std::clamp((edge.x * offset.x + edge.y * offset.y) / lengthSquared, 0.0f, 1.0f)
                               : 0.0f;
    const float dx = offset.x - edge.x * position;
    const float dy = offset.y - edge.y * position;
    return dx * dx + dy * dy;
}

/// @brief Far 面の上辺から Camera の上方向へ伸びる三角マーカーを投影する
[[nodiscard]] std::optional<std::array<ImVec2, 3>> project_camera_up_marker(
    const std::array<math::float3, 8> &a_corners, const math::float4x4 &a_viewProjection, ImVec2 a_min, ImVec2 a_max)
{
    const auto halfRight = (a_corners[6] - a_corners[7]) * 0.5f;
    const auto halfUp = (a_corners[7] - a_corners[4]) * 0.5f;
    const float halfWidth = math::length(halfRight);
    if (halfWidth <= 0.0f)
    {
        return std::nullopt;
    }
    // 過去 Engine の比率で Far 面の上辺中央に付け、Camera をロールすると一緒に回る
    const auto center = a_corners[7] + halfRight;
    const auto halfBase = halfRight * (0.38f * (std::min)(1.0f, math::length(halfUp) / halfWidth));
    const auto left = project_overlay(center - halfBase, a_viewProjection, a_min, a_max, false);
    const auto right = project_overlay(center + halfBase, a_viewProjection, a_min, a_max, false);
    const auto apex = project_overlay(center + halfUp * 0.52f, a_viewProjection, a_min, a_max, false);
    if (!left || !right || !apex)
    {
        return std::nullopt;
    }
    const float winding = (apex->x - left->x) * (right->y - left->y) -
                          (apex->y - left->y) * (right->x - left->x);
    if (!std::isfinite(winding) || std::abs(winding) < 1.0f)
    {
        return std::nullopt;
    }
    // ImGui の塗りつぶしと縁のアンチエイリアスが表裏どちらからも同じになる順序で渡す
    return winding > 0.0f ? std::array{*left, *apex, *right} : std::array{*right, *apex, *left};
}

/// @brief Camera の原点にアイコンを重ね、アイコンや視錐台から Camera を選べるようにする
[[nodiscard]] std::string_view draw_scene_markers(const EditorUiContext &a_context, ImDrawList &a_drawList,
                                                 ImVec2 a_min, ImVec2 a_max, bool a_allowPick)
{
    const auto &camera = *a_context.sceneViewDebugCamera;
    const auto viewProjection = camera.view * camera.projection;
    const auto mouse = ImGui::GetIO().MousePos;
    // Hierarchy と同じ Glyph を使い、Camera までの距離にかかわらず画面上の大きさを揃える
    constexpr auto k_icon = editor_icon::k_camera;
    const auto *iconEnd = k_icon.data() + k_icon.size();
    auto *font = ImGui::GetFont();
    const float iconSize = ImGui::GetFontSize() * 1.35f;
    const auto iconExtent = font->CalcTextSizeA(iconSize, FLT_MAX, 0.0f, k_icon.data(), iconEnd);
    const float badgeRadius = (std::max)(iconExtent.x, iconExtent.y) * 0.5f + 3.0f;
    std::string_view originHit;
    std::string_view upMarkerHit;
    std::string_view edgeHit;
    float nearestEdgeSquared = 4.0f * 4.0f;
    for (const auto &marker : a_context.sceneViewCameraMarkers)
    {
        const bool isSelected = a_context.sceneViewSelection &&
                                a_context.sceneViewSelection->objectId == marker.objectId;
        const auto color = isSelected ? IM_COL32(255, 158, 43, 255) : IM_COL32(115, 201, 255, 255);
        if (const auto point = project_overlay(marker.position, viewProjection, a_min, a_max))
        {
            const ImVec2 iconPosition{point->x - iconExtent.x * 0.5f, point->y - iconExtent.y * 0.5f};
            a_drawList.AddCircleFilled(*point, badgeRadius, IM_COL32(15, 20, 28, 230));
            a_drawList.AddText(font, iconSize, iconPosition, color, k_icon.data(), iconEnd);
            const float dx = mouse.x - point->x;
            const float dy = mouse.y - point->y;
            if (a_allowPick && dx * dx + dy * dy <= badgeRadius * badgeRadius)
            {
                originHit = marker.objectId;
            }
        }
        if (!marker.frustumCorners)
        {
            continue;
        }
        const auto &corners = *marker.frustumCorners;
        if (const auto triangle = project_camera_up_marker(corners, viewProjection, a_min, a_max))
        {
            const auto &[left, apex, right] = *triangle;
            a_drawList.AddTriangleFilled(left, apex, right, color);
            if (a_allowPick && ImTriangleContainsPoint(left, apex, right, mouse))
            {
                upMarkerHit = marker.objectId;
            }
        }
        if (!a_allowPick)
        {
            continue;
        }
        const auto checkEdge = [&](const math::float3 &a_start, const math::float3 &a_end)
        {
            if (const auto edge = project_overlay_edge(a_start, a_end, viewProjection, a_min, a_max))
            {
                const float distanceSquared = camera_edge_distance_squared(mouse, *edge);
                if (distanceSquared < nearestEdgeSquared)
                {
                    nearestEdgeSquared = distanceSquared;
                    edgeHit = marker.objectId;
                }
            }
        };
        for (std::size_t index = 0; index < 4; ++index)
        {
            const std::size_t next = (index + 1) % 4;
            checkEdge(corners[index], corners[next]);
            checkEdge(corners[index + 4], corners[next + 4]);
            checkEdge(corners[index], corners[index + 4]);
            checkEdge(marker.position, corners[index]);
        }
    }
    if (!originHit.empty())
    {
        return originHit;
    }
    return upMarkerHit.empty() ? edgeHit : upMarkerHit;
}

constexpr auto k_path = IM_COL32(66, 217, 246, 255);

/// @brief 選択中の経路と Timeline で参照する経路を同じ分割数で投影する
void draw_spline_curve(std::span<const math::SplineControlPoint> a_points, bool a_closed,
                       const math::float4x4 &a_projection, ImDrawList &a_drawList, const ImRect &a_image)
{
    const std::size_t segments = a_points.size() - (a_closed ? 0 : 1);
    for (std::size_t i = 0; i < segments; ++i)
    {
        const auto &start = a_points[i];
        const auto &end = a_points[(i + 1) % a_points.size()];
        const auto controls = spline_controls(start, end);
        const bool linear = start.interpolation == math::SplineInterpolation::Linear;
        constexpr int k_curveSteps = 32;
        const int steps = linear ? 1 : k_curveSteps;
        auto previous = start.position;
        for (int j = 1; j <= steps; ++j)
        {
            const auto next = linear ? end.position : math::cubic_bezier(controls, static_cast<float>(j) / steps);
            if (const auto segment = project_overlay_edge(previous, next, a_projection, a_image.Min, a_image.Max))
            {
                const auto [p, q] = *segment;
                a_drawList.AddLine(p, q, k_path, 2.0f);
                // 矢印の大きさを画面上で一定にし、経路の進行方向を示す
                const float length = std::hypot(q.x - p.x, q.y - p.y);
                if (j == (steps + 1) / 2 && length > 0.01f)
                {
                    const ImVec2 dir{(q.x - p.x) / length, (q.y - p.y) / length};
                    const ImVec2 mid{(p.x + q.x) * 0.5f, (p.y + q.y) * 0.5f};
                    a_drawList.AddTriangleFilled({mid.x + dir.x * 6, mid.y + dir.y * 6},
                                                 {mid.x - dir.x * 5 - dir.y * 5, mid.y - dir.y * 5 + dir.x * 5},
                                                 {mid.x - dir.x * 5 + dir.y * 5, mid.y - dir.y * 5 - dir.x * 5},
                                                 k_path);
                }
            }
            previous = next;
        }
    }

}

/// @brief 選択中の経路を Scene View の画像だけに重ねる。クリック時はマウスに最も近い操作点を優先する
[[nodiscard]] bool draw_scene_spline(const EditorUiContext &a_context, EditorUiState::SplineEdit &a_edit,
                                     const SceneSplineDescriptor &a_path, ImDrawList &a_drawList, const ImRect &a_image,
                                     bool a_allowPick)
{
    using Handle = EditorUiState::SplineEdit::Handle;
    const auto &camera = *a_context.sceneViewDebugCamera;
    const auto projection = a_context.sceneViewSelection->world * camera.view * camera.projection;
    constexpr auto k_selected = IM_COL32(255, 178, 55, 255);
    constexpr auto k_tangent = IM_COL32(245, 124, 178, 255);
    const auto &points = a_path.points;
    draw_spline_curve(points, a_path.isClosed, projection, a_drawList, a_image);

    // 距離表は既に回転と Scale を含む。移動中のリングと名前付きマーカーは入力を取得しない
    if (const auto &preview = a_edit.preview; preview.travel && !a_edit.draft)
    {
        auto translation = math::float4x4::identity();
        translation.values[3] = preview.world.values[3];
        const auto view = translation * camera.view * camera.projection;
        constexpr auto k_marker = IM_COL32(255, 221, 100, 255);
        constexpr auto k_previewCursor = IM_COL32(102, 255, 156, 255);
        for (const auto &entry : a_path.motion.markers)
        {
            if (entry.distance > preview.travel->length)
            {
                continue;
            }
            const auto sample = preview.route.evaluate_distance(entry.distance);
            if (sample.has_value())
            {
                if (auto p = project_overlay(sample.try_value()->position, view, a_image.Min, a_image.Max))
                {
                    a_drawList.AddLine({p->x, p->y - 17}, *p, k_marker, 2.0f);
                    a_drawList.AddText({p->x + 3, p->y - 17 - ImGui::GetFontSize()}, k_marker, entry.name.c_str());
                }
            }
        }
        if (auto p = project_overlay(preview.travel->sample.position, view, a_image.Min, a_image.Max))
        {
            a_drawList.AddCircle(*p, 11.0f, IM_COL32_BLACK, 24, 5.0f);
            a_drawList.AddCircle(*p, 11.0f, k_previewCursor, 24, 3.0f);
        }
    }
    const auto mouse = ImGui::GetIO().MousePos;
    float nearest = 9.0f;
    auto hitIndex = a_edit.index;
    auto hitHandle = a_edit.handle;
    const auto marker = [&](math::float3 a_position, std::size_t a_index, Handle a_handle)
    {
        const auto p = project_overlay(a_position, projection, a_image.Min, a_image.Max);
        if (!p)
        {
            return;
        }
        const bool selected = a_edit.index == a_index && a_edit.handle == a_handle;
        const bool point = a_handle == Handle::Point;
        const float radius = selected ? 6.0f : point ? 5.0f : 4.0f;
        a_drawList.AddCircleFilled(*p, radius + 1.0f, IM_COL32_BLACK);
        a_drawList.AddCircleFilled(*p, radius, selected ? k_selected : point ? k_path : k_tangent);
        const float distance = std::hypot(p->x - mouse.x, p->y - mouse.y);
        if (distance < nearest)
        {
            nearest = distance;
            hitIndex = a_index;
            hitHandle = a_handle;
        }
    };
    for (std::size_t i = 0; i < points.size(); ++i)
    {
        marker(points[i].position, i, Handle::Point);
    }
    if (a_edit.is_active() && a_edit.index < points.size())
    {
        const auto &origin = points[a_edit.index].position;
        for (const auto handle : {Handle::Incoming, Handle::Outgoing})
        {
            if (a_edit.has_handle(a_path, handle))
            {
                const auto position = a_edit.position(a_path, handle);
                if (auto line = project_overlay_edge(origin, position, projection, a_image.Min, a_image.Max))
                {
                    a_drawList.AddLine((*line)[0], (*line)[1], k_tangent, 1.5f);
                }
                marker(position, a_edit.index, handle);
            }
        }
    }
    if (!a_allowPick || !a_edit.is_active() || nearest >= 9.0f)
    {
        return false;
    }
    a_edit.index = hitIndex;
    a_edit.handle = hitHandle;
    return true;
}

/// @brief ImGuizmo の操作を一回の Begin / Preview / Commit にまとめ、入力を使った場合に true を返す
[[nodiscard]] bool manipulate_scene_object(const EditorUiContext &a_context, EditorUiState &a_state,
                                           std::vector<EditorAction> &a_actions, ImDrawList &a_drawList, ImVec2 a_min,
                                           ImVec2 a_max, bool a_isToolbarInput, const SceneSplineDescriptor *a_spline)
{
    if (!a_context.sceneViewSelection || a_context.sceneViewSelection->objectId.empty() ||
        a_context.isPlaying || a_context.isPlayBusy)
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
        return false;
    }
    auto selected = *a_context.sceneViewSelection;
    const bool isEditing = !a_state.gizmoObjectId.empty();
    if (isEditing && selected.objectId != a_state.gizmoObjectId)
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
        return true;
    }
    if (isEditing && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CancelTransformEdit);
        return true;
    }
    if (isEditing)
    {
        ImGui::KeepAliveID(a_state.gizmoActiveId);
    }

    using Mode = EditorUiState::SceneGizmoMode;
    const bool isCameraMoving = ImGui::IsMouseDown(ImGuiMouseButton_Right) ||
                                ImGui::IsMouseDown(ImGuiMouseButton_Middle);
    if (!a_spline && !isEditing && !a_isToolbarInput && !isCameraMoving && ImGui::IsItemHovered() &&
        !ImGui::IsAnyItemActive() && !ImGui::GetIO().WantTextInput && !ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt)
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
    auto &edit = a_state.spline;
    if (a_spline)
    {
        // 点に対しては選択 Object 自体が親になる。逆変換にも同じ行列を使う
        const auto &path = edit.draft ? *edit.draft : *a_spline;
        const auto local = edit.position(path, edit.handle);
        auto origin = math::transform_point(local, selected.world);
        if (!origin.has_value())
        {
            finish_scene_gizmo(a_state, a_actions, EditorActionKind::CancelTransformEdit);
            return isEditing;
        }
        pose.position = origin.take_value();
        selected.parentWorld = selected.world;
        selected.local = math::floatTransform{local};
    }
    auto world = pose.to_matrix();
    if (!world.has_value())
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
        return isEditing;
    }
    const auto &camera = *a_context.sceneViewDebugCamera;
    // ImGuizmo は Camera 空間の +Z で深度方向を判定する。投影結果は同じまま基底を反転する
    const auto flipZ = math::scale_matrix(math::float3{1.0f, 1.0f, -1.0f});
    const auto view = gizmo_matrix_values(camera.view * flipZ);
    const auto projection = gizmo_matrix_values(flipZ * camera.projection);
    auto model = gizmo_matrix_values(*world.try_value());
    const bool isImageClick = !ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsItemHovered();
    ImGuizmo::Enable(isEditing || (!a_isToolbarInput && !a_state.shouldReleaseGizmo && !a_state.hasEdit &&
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
    const auto operation = a_state.gizmo_mode() == Mode::Translate ? ImGuizmo::TRANSLATE
                           : a_state.gizmo_mode() == Mode::Rotate  ? ImGuizmo::ROTATE
                                                                   : ImGuizmo::SCALE;
    const auto mode = a_state.isSceneGizmoLocal ? ImGuizmo::LOCAL : ImGuizmo::WORLD;
    // 移動は距離、回転は度数、拡縮はドラッグ開始時からの倍率を使う
    const auto step = a_state.snapIncrements[static_cast<std::size_t>(a_state.gizmo_mode())];
    const std::array steps{step, step, step};
    const bool shouldSnap = a_state.snapGizmo || ImGui::GetIO().KeyCtrl;
    // ImGuizmo の Scale スナップは未操作軸の 1 倍も丸めるため、拡縮だけは生の倍率を受け取る
    const bool snapScale = shouldSnap && a_state.gizmo_mode() == Mode::Scale;
    const bool manipulated = ImGuizmo::Manipulate(view.data(), projection.data(), operation, mode, model.data(),
                                                  nullptr, shouldSnap && !snapScale ? steps.data() : nullptr);
    // 接線を選び直しただけでも行列の再計算で差が出る。実際にポインターが動くまで値を保持する
    const bool changed = manipulated && (!a_spline || ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left, 0.5f));
    // Widget は別 Window で Mouse Release を処理しない場合があるため、UI 側でも確定を判定する
    const bool isUsing = ImGuizmo::IsUsing() && ImGui::IsMouseDown(ImGuiMouseButton_Left);
    if (!isEditing && (isUsing || changed))
    {
        if (a_spline)
        {
            edit.draft = *a_spline;
            edit.moved = false;
        }
        else
        {
            emit_editor_action(a_actions, EditorActionKind::BeginTransformEdit, selected.objectId);
        }
        a_state.gizmoObjectId = selected.objectId;
        a_state.gizmoStartScale = selected.local.scale;
        // Image と ImGuizmo 自体は Active ID を取らないため、未 Dock の Window が Drag されないようにする
        a_state.gizmoActiveId = ImGui::GetID("##SceneGizmoDrag");
        ImGui::SetActiveID(a_state.gizmoActiveId, ImGui::GetCurrentWindow());
        ImGui::KeepAliveID(a_state.gizmoActiveId);
    }
    if (changed && !a_state.gizmoObjectId.empty())
    {
        if (const auto local = apply_gizmo_matrix(selected, a_state, model, snapScale ? step : 0.0f))
        {
            if (edit.draft)
            {
                edit.move_to(local->position);
                edit.moved = true;
            }
            else
            {
                emit_editor_action(a_actions, EditorActionKind::PreviewTransform, selected.objectId, *local);
            }
        }
    }
    if (!isUsing)
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
    }
    return isUsing || isEditing || changed;
}

/// @brief 操作部から始まった Mouse 操作を、ポインターが画像側へ移動しても解放まで遮る
[[nodiscard]] bool is_toolbar_pointer_input(EditorUiState &a_state, const std::optional<ImRect> &a_toolbar)
{
    const bool isHovered = a_toolbar && a_toolbar->Contains(ImGui::GetIO().MousePos);
    bool blocked = isHovered;
    auto &capture = a_state.sceneToolbarMouseCapture;
    for (std::size_t index = 0; index < capture.size(); ++index)
    {
        const auto button = static_cast<ImGuiMouseButton>(index);
        capture[index] |= isHovered && ImGui::IsMouseClicked(button);
        blocked |= capture[index];
        capture[index] &= ImGui::IsMouseDown(button);
    }
    return blocked;
}

/// @brief 押下中の画像入力を手放し、他の Item がすでに得た Active ID は保護する
void clear_scene_pick(EditorUiState::ScenePickInput &a_pick)
{
    if (a_pick.activeId != 0 && ImGui::GetActiveID() == a_pick.activeId)
    {
        ImGui::ClearActiveID();
    }
    a_pick = {};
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
            const auto mouse = ImGui::GetIO().MouseClickedPos[button];
            pick.ndc = {2.0f * (mouse.x - a_image.Min.x) / a_image.GetWidth() - 1.0f,
                        1.0f - 2.0f * (mouse.y - a_image.Min.y) / a_image.GetHeight()};
            pick.cameraObjectId = a_hoveredCamera;
            pick.selectionMode = ImGui::GetIO().KeyCtrl ? EditorSelectionMode::Toggle : EditorSelectionMode::Replace;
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
    const auto start = io.MouseClickedPos[button];
    const float dx = io.MousePos.x - start.x;
    const float dy = io.MousePos.y - start.y;
    // 解放と同じ Frame に動いた距離も、押下中の最大距離と合わせて確認する
    const bool isClick = ImGui::IsMouseReleased(button) && a_isImageHovered &&
                         dx * dx + dy * dy <= io.MouseDragThreshold * io.MouseDragThreshold &&
                         !ImGui::IsMouseDragPastThreshold(button);
    const auto ndc = pick.ndc;
    const auto selectionMode = pick.selectionMode;
    auto cameraObjectId = std::move(pick.cameraObjectId);
    clear_scene_pick(pick);
    if (!isClick)
    {
        return;
    }
    finish_transform_input(a_state, a_actions);
    EditorAction action;
    action.kind = EditorActionKind::PickSceneObject;
    action.objectId = std::move(cameraObjectId);
    action.scenePickNdc = ndc;
    action.selectionMode = selectionMode;
    a_actions.push_back(std::move(action));
}
} // namespace

void finish_scene_gizmo(EditorUiState &a_state, std::vector<EditorAction> &a_actions, EditorActionKind a_kind)
{
    if (a_state.gizmoObjectId.empty())
    {
        return;
    }
    auto &edit = a_state.spline;
    if (edit.draft)
    {
        if (a_kind == EditorActionKind::CommitTransformEdit && edit.moved)
        {
            emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_state.gizmoObjectId);
            a_actions.back().componentValues = std::move(*edit.draft);
        }
        edit.draft.reset();
    }
    else
    {
        emit_editor_action(a_actions, a_kind, a_state.gizmoObjectId);
    }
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
                     bool a_isInputBlocked, const SceneSplineDescriptor *a_spline)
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
    // 診断用に描画経路を勝手に変更せず、必要な設定をメニューに表示する
    const auto available = [&](SceneDisplay a_mode)
    {
        return (a_mode != SceneDisplay::GBuffer || a_context.hasSceneGBuffer) &&
               (a_mode != SceneDisplay::MeshletId || (a_context.usesSceneMeshShader && !a_state.isSceneWireframe));
    };
    if (!available(a_state.sceneDisplay))
    {
        a_state.sceneDisplay = SceneDisplay::Lit;
    }
    // GBuffer の 6 タイルに対して通常の全画面座標で選択や Gizmo 操作を行わない
    const bool isOverview = a_state.sceneDisplay == SceneDisplay::GBuffer;
    const bool isVisible = draw_view_image(a_context, a_context.sceneTextureId);
    const ImRect image{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    const bool isImageHovered = isVisible && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem |
                                                                 ImGuiHoveredFlags_NoNavOverride);
    const SceneToolbarLabels labels{
        {a_context.text("Gizmos###SceneGizmos", "ギズモ###SceneGizmos"),
         a_context.text("Wireframe###SceneWireframe", "ワイヤーフレーム###SceneWireframe"),
         a_context.text("Bones###SceneBones", "ボーン###SceneBones")},
        {a_context.text("Move###GizmoMove", "移動###GizmoMove"),
         a_context.text("Rotate###GizmoRotate", "回転###GizmoRotate"),
         a_context.text("Scale###GizmoScale", "拡縮###GizmoScale")},
        {"World", "Local", a_context.text("Snap###GizmoSnap", "スナップ###GizmoSnap")}};
    const bool hasTransform = !isOverview && a_state.showSceneGizmos && a_context.sceneViewSelection && !a_context.isPlaying;
    const auto toolbar = isVisible ? toolbar_bounds(image, labels, hasTransform, a_state.snapGizmo) : std::nullopt;
    const float width = 158.0f * ImGui::GetFontSize() / 16.0f;
    ImVec2 menuPosition{image.Max.x - width - k_toolbarInset, image.Min.y + k_toolbarInset};
    if (toolbar && menuPosition.x <= toolbar->Max.x)
    {
        // Game View と左右に並べたときも表示切替を操作できるようにする
        menuPosition.y = toolbar->Max.y + ImGui::GetStyle().ItemSpacing.y;
    }
    const bool hasDisplayMenu = isVisible && menuPosition.x >= image.Min.x &&
                                menuPosition.y + ImGui::GetFrameHeight() <= image.Max.y;
    const bool isDisplayInput = hasDisplayMenu && ImGui::IsMouseHoveringRect(
        menuPosition, {image.Max.x - k_toolbarInset, menuPosition.y + ImGui::GetFrameHeight()});
    const bool isToolbarInput = is_toolbar_pointer_input(a_state, toolbar) || isDisplayInput;
    const bool isCameraInput = ImGui::IsMouseDown(ImGuiMouseButton_Right) ||
                               ImGui::IsMouseDown(ImGuiMouseButton_Middle) ||
                               ImGui::IsMouseReleased(ImGuiMouseButton_Right) ||
                               ImGui::IsMouseReleased(ImGuiMouseButton_Middle) || ImGui::GetIO().MouseWheel != 0.0f;
    const bool isPickBlocked = isOverview || !isVisible || a_isInputBlocked || a_context.isPlayBusy || isToolbarInput ||
                               isCameraInput || ImGui::IsDragDropActive() || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    const bool isPickPress = isImageHovered && !isPickBlocked && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    if (isPickPress && ImGui::GetInputTextState(ImGui::GetActiveID()))
    {
        // Scene View より後に描く検索欄もこのクリックで編集を終える。Drag 中の別 Widget は奪わない
        ImGui::ClearActiveID();
    }
    bool isGizmoManipulating = false;
    std::string_view hoveredCamera;
    if (isVisible && !isOverview && a_state.showSceneGizmos && a_context.sceneViewDebugCamera)
    {
        auto &drawList = *ImGui::GetWindowDrawList();
        drawList.PushClipRect(image.Min, image.Max, true);
        struct ClipScope final
        {
            ImDrawList &drawList;
            /// @brief Action 確保の失敗でも Scene View の Clip を復元する
            ~ClipScope() { drawList.PopClipRect(); }
        } clip{drawList};
        hoveredCamera = draw_scene_markers(a_context, drawList, image.Min, image.Max, isPickPress);
        if (a_context.lastSurface)
        {
            // 記録時点の値を示す。ImGui Item を増やさず背後の画像をクリック可能にする
            const auto &p = a_context.lastSurface->position;
            const auto &n = a_context.lastSurface->normal;
            char label[256]{};
            std::snprintf(label, sizeof(label), "Hit  XYZ  %.3f  %.3f  %.3f\n     N    %.3f  %.3f  %.3f",
                          p.x, p.y, p.z, n.x, n.y, n.z);
            const auto size = ImGui::CalcTextSize(label);
            const ImVec2 start{image.Min.x + 8.0f, image.Max.y - size.y - 16.0f};
            drawList.AddRectFilled(start, {start.x + size.x + 12.0f, image.Max.y - 8.0f}, IM_COL32(17, 23, 33, 224),
                                   4.0f);
            drawList.AddText({start.x + 6.0f, start.y + 4.0f}, IM_COL32_WHITE, label);
        }
        auto &edit = a_state.spline;
        const bool showPath =
            a_spline && a_context.sceneViewSelection && a_context.sceneViewSelection->objectId == edit.objectId;
        if (showPath)
        {
            const auto &path = edit.draft ? *edit.draft : *a_spline;
            isGizmoManipulating =
                draw_scene_spline(a_context, edit, path, drawList, image, isPickPress && !ImGui::IsAnyItemActive());
        }
        const auto &timeline = a_state.timeline;
        if (timeline.cursor && timeline.player)
        {
            // Timeline の表示は選択を変えず、Gizmo や Object 選択の入力も消費しない
            const auto &camera = *a_context.sceneViewDebugCamera;
            const auto view = timeline.translation * camera.view * camera.projection;
            if (!showPath || timeline.player->definition().splineId != edit.objectId)
            {
                draw_spline_curve(timeline.route.points(), timeline.route.is_closed(), view, drawList, image);
            }
            if (const auto p = project_overlay(*timeline.cursor, view, image.Min, image.Max))
            {
                drawList.AddCircle(*p, 9.0f, IM_COL32_BLACK, 24, 6.0f);
                drawList.AddCircle(*p, 9.0f, IM_COL32(255, 100, 187, 255), 24, 3.0f);
            }
        }
        if (!a_isInputBlocked && (!edit.is_active() || (showPath && edit.index < a_spline->points.size())))
        {
            // クリックだけで離した場合も、背後の Object への選択要求を送らない
            isGizmoManipulating |=
                manipulate_scene_object(a_context, a_state, a_actions, drawList, image.Min, image.Max, isToolbarInput,
                                        edit.is_active() ? a_spline : nullptr);
        }
        else if (edit.draft)
        {
            finish_scene_gizmo(a_state, a_actions, EditorActionKind::CancelTransformEdit);
        }
    }
    else if (!a_isInputBlocked)
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CommitTransformEdit);
    }
    pick_scene_object(a_state, a_actions, image, isImageHovered, isPickBlocked || isGizmoManipulating, hoveredCamera);
    if (isVisible && !a_isInputBlocked && !isToolbarInput && !isGizmoManipulating && ImGui::IsItemHovered())
    {
        navigate_scene_view(a_context, a_actions);
    }
    if (toolbar)
    {
        draw_scene_gizmo_toolbar(a_context, a_state, *toolbar, labels, hasTransform);
    }
    if (hasDisplayMenu)
    {
        // 診断表示は主 View のみに適用し、Game View の色と入力は独立させる
        const std::array modes{
            a_context.text("Lit", "通常"), a_context.text("Base Color", "ベースカラー"),
            a_context.text("Normal", "法線"), a_context.text("Depth", "深度"),
            a_context.text("Roughness", "粗さ"), a_context.text("Metallic", "金属度"),
            a_context.text("Material ID", "マテリアル ID"), a_context.text("Cluster Lights", "クラスタ光源数"),
            a_context.text("Direct Light", "直接光"), a_context.text("Indirect Light", "間接光"),
            a_context.text("Mip Level", "ミップレベル"), a_context.text("SSAO", "環境遮蔽"),
            a_context.text("Motion Vectors", "モーションベクトル"),
            a_context.text("Emission", "発光"), a_context.text("Material AO", "マテリアルの遮蔽"),
            a_context.text("Shading Model", "反射モデル"), a_context.text("Tangent", "接線"),
            a_context.text("Anisotropy", "異方性反射"), a_context.text("Clear Coat", "クリアコート"),
            a_context.text("Coat Roughness", "コートの粗さ"), a_context.text("Sheen", "布の光沢"),
            a_context.text("Entity ID", "Entity ID"), a_context.text("Meshlet ID", "Meshlet ID"),
            a_context.text("Overdraw", "重複描画"), a_context.text("VRS Regions", "VRS 領域"),
            a_context.text("GBuffer", "GBuffer 一覧")};
        static_assert(modes.size() == static_cast<std::size_t>(SceneDisplay::Count));
        const auto cursor = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(menuPosition);
        ImGui::SetNextItemWidth(width);
        if (ImGui::BeginCombo("##SceneDisplay", modes[static_cast<std::size_t>(a_state.sceneDisplay)],
                              ImGuiComboFlags_HeightLarge))
        {
            for (std::size_t index = 0; index < modes.size(); ++index)
            {
                const auto mode = static_cast<SceneDisplay>(index);
                ImGui::BeginDisabled(!available(mode));
                if (ImGui::Selectable(modes[index], a_state.sceneDisplay == mode))
                {
                    a_state.sceneDisplay = mode;
                }
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                {
                    if (mode == SceneDisplay::GBuffer)
                    {
                        ImGui::SetTooltip("%s", a_context.text(
                            "Deferred only. Top: Base Color / Normal / Emission\nBottom: Layers / Tangent / Depth",
                            "Deferred 専用。上段はベースカラー・法線・発光\n下段は拡張材質・接線・深度"));
                    }
                    else if (mode == SceneDisplay::MeshletId)
                    {
                        ImGui::SetTooltip("%s", a_context.text("Classic Forward with Mesh Shader. Indexed draws are gray.",
                            "Classic の Forward で Mesh Shader を有効にします。通常の頂点描画は灰色です。"));
                    }
                }
            }
            ImGui::EndCombo();
        }
        // ヒートマップの色を読み取れるよう、現在の凡例を画像上に固定する
        const char *legend = nullptr;
        if (a_state.sceneDisplay == SceneDisplay::Overdraw)
        {
            legend = a_context.text("Blue 1 / Cyan 2 / Green 3-4 / Gold 5-8 / Red 9-15 / White 16+",
                                    "青 1 / 水色 2 / 緑 3-4 / 黄 5-8 / 赤 9-15 / 白 16+");
        }
        else if (a_state.sceneDisplay == SceneDisplay::ShadingRate)
        {
            legend = a_context.text("Green 1x1 / Gold 2x1 / Purple 1x2 / Red 2x2",
                                    "緑 1x1 / 黄 2x1 / 紫 1x2 / 赤 2x2");
        }
        else if (a_state.sceneDisplay == SceneDisplay::ShadingModel)
        {
            legend = a_context.text("Blue Diffuse / Orange PBR", "青 拡散反射 / オレンジ PBR");
        }
        else if (a_state.sceneDisplay == SceneDisplay::GBuffer)
        {
            legend = a_context.text("Base Color / Normal / Emission   |   Layers / Tangent / Depth",
                                    "上段 ベースカラー・法線・発光   下段 拡張材質・接線・深度");
        }
        if (legend)
        {
            auto *draw = ImGui::GetWindowDrawList();
            const float padding = 5.0f;
            const auto size = ImGui::CalcTextSize(legend, nullptr, false, (std::max)(1.0f, image.GetWidth() - 4 * padding));
            const ImVec2 origin{image.Min.x + 2 * padding, image.Max.y - size.y - 2 * padding};
            draw->PushClipRect(image.Min, image.Max, true);
            draw->AddRectFilled({origin.x - padding, origin.y - padding},
                                {origin.x + size.x + padding, origin.y + size.y + padding}, IM_COL32(0, 0, 0, 190), 4);
            draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), origin, IM_COL32_WHITE, legend, nullptr,
                          (std::max)(1.0f, image.GetWidth() - 4 * padding));
            draw->PopClipRect();
        }
        ImGui::SetCursorScreenPos(cursor);
    }
    return isVisible;
}

bool draw_game_view(const EditorUiContext &a_context, bool a_focusOnPlay, std::optional<math::float2> &a_pointer,
                    std::optional<std::array<float, 4>> &a_clientRect)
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
    if (auto *preview = a_context.gameDisplay)
    {
        const auto &value = preview->active;
        if (ImGui::Button(a_context.text("Display###GameDisplay", "ディスプレイ###GameDisplay")))
        {
            ImGui::OpenPopup("GameDisplayPopup");
        }
        ImGui::SameLine();
        ImGui::Text("%u x %u", value.width, value.height);
        if (ImGui::BeginPopup("GameDisplayPopup"))
        {
            const auto *saved = a_context.build.appSettings;
            draw_game_display_preview(a_context.language, *preview, saved ? saved->display : DisplaySettings{});
            ImGui::EndPopup();
        }
        const auto rect = fit_display(value.width, value.height, value.aspectWidth, value.aspectHeight);
        // 余白を含むウィンドウ全体を配置し、入力範囲は内側の Image に限定する
        const auto area = ImGui::GetContentRegionAvail();
        const auto scale = (std::min)(area.x / value.width, area.y / value.height);
        if (scale <= 0)
        {
            return false;
        }
        const auto cursor = ImGui::GetCursorScreenPos();
        const ImVec2 top{cursor.x + (area.x - scale * value.width) / 2, cursor.y + (area.y - scale * value.height) / 2};
        ImGui::GetWindowDrawList()->AddRectFilled(top, {top.x + value.width * scale, top.y + value.height * scale},
                                                  IM_COL32_BLACK);
        ImGui::SetCursorScreenPos({top.x + rect.x * scale, top.y + rect.y * scale});
        ImGui::Image(ImTextureRef(static_cast<ImTextureID>(a_context.gameTextureId)),
                     {rect.width * scale, rect.height * scale});
    }
    else
    {
        if (!draw_view_image(a_context, a_context.gameTextureId))
        {
            return false;
        }
    }
    const bool isVisible = ImGui::IsItemVisible();
    if (isVisible && a_context.isPlaying && !a_context.isPlayBusy && ImGui::IsItemHovered() &&
        !ImGui::IsAnyItemActive())
    {
        // Image は Active ID を持たないため、クリックで Game View に明示的に Focus を移す
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            ImGui::SetWindowFocus();
        }
        if (ImGui::IsWindowFocused())
        {
            // Game View の余白と DPI を除き、描画画像の左上からの位置を子プロセスへ渡す
            const ImRect image{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
            const auto mouse = ImGui::GetIO().MousePos;
            if (const auto point = game_pointer(mouse.x, mouse.y,
                                                {image.Min.x, image.Min.y, image.GetWidth(), image.GetHeight()}))
            {
                a_pointer = math::float2{(*point)[0], (*point)[1]};
            }
            // OS の押下と ImGui の押下通知は異なる Frame に届くことがある。画像の Client 内矩形で合わせる
            const auto *viewport = ImGui::GetWindowViewport();
            if (viewport->Size.x > 0.0f && viewport->Size.y > 0.0f && image.GetWidth() > 0.0f && image.GetHeight() > 0.0f)
            {
                a_clientRect = std::array{(image.Min.x - viewport->Pos.x) / viewport->Size.x,
                                          (image.Min.y - viewport->Pos.y) / viewport->Size.y,
                                          image.GetWidth() / viewport->Size.x, image.GetHeight() / viewport->Size.y};
            }
        }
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
    {
        return;
    }
    const bool isBusy = a_context.build.isBuilding || a_context.script.isBusy || a_context.isPlayBusy;
    auto activity = a_context.build.isBuilding ? a_context.build.statusText : a_context.script.statusText;
    if (isBusy && activity.empty())
        activity = a_context.isPlayBusy ? a_context.text("Starting Play...", "再生を開始中...")
                                        : a_context.text("Working...", "処理中...");
    const bool hasError = !a_context.errorText.empty();
    auto message = hasError ? a_context.errorText : (isBusy ? activity : a_context.noticeText);
    const auto &views = a_state.viewVisibility;
    if (!hasError && !isBusy && views.isSceneVisible && views.isGameVisible && views.isSceneWireframe)
    {
        // 現行の共有 Graph は両 View の描画方式を別々に決定できない
        message = a_context.text(
            "Wireframe also disables Mesh Shader, DXR and VRS in Game View. Use Solid to restore them.",
            "ワイヤーフレーム中はゲームビューでも Mesh Shader・DXR・VRS が無効です。ソリッド表示で戻ります。");
    }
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
    {
        ImGui::PushStyleColor(ImGuiCol_Text, {1.0f, 0.45f, 0.4f, 1.0f});
    }
    ImGui::TextUnformatted(message.data(), message.data() + message.size());
    if (hasError)
    {
        ImGui::PopStyleColor();
    }
}

namespace
{
/// @brief 登録済みの表示設定だけを読み書きし、Host に渡す操作は通常のメニューと同じ経路を通す
std::string execute_console_command(std::string_view a_command, const EditorUiContext &a_context,
                                    EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    if (a_command == "help")
    {
        return "wireframe / bones / gizmos / snap / shadows [on|off]  |  stats  |  reload shaders  |  clear";
    }
    if (a_command == "clear" || a_command.empty())
    {
        return {};
    }
    if (a_command == "stats")
    {
        emit_editor_action(a_actions, EditorActionKind::ToggleDiagnostics);
        return {};
    }
    if (a_command == "reload shaders")
    {
        if (a_context.isPlaying || a_context.isPlayBusy)
        {
            return a_context.text("Stop Play first.", "Play を停止してください。");
        }
        emit_editor_action(a_actions, EditorActionKind::ReloadShaders);
        return {};
    }
    const auto separator = a_command.find(' ');
    const auto key = a_command.substr(0, separator);
    const auto value = separator == std::string_view::npos ? std::string_view{} : a_command.substr(separator + 1);
    const std::pair<std::string_view, bool *> settings[] = {
        {"wireframe", &a_state.isSceneWireframe}, {"bones", &a_state.showSceneBones},
        {"gizmos", &a_state.showSceneGizmos}, {"snap", &a_state.snapGizmo}, {"shadows", &a_state.showSceneShadowAtlas}};
    for (const auto &[name, enabled] : settings)
    {
        if (key != name)
        {
            continue;
        }
        if (value == "on" || value == "off")
        {
            *enabled = value == "on";
        }
        else if (!value.empty())
        {
            return std::string(name) + " [on|off]";
        }
        return std::string(name) + (*enabled ? " on" : " off");
    }
    return a_context.text("Unknown command. Type help.", "不明なコマンドです。help で一覧を表示します。");
}
} // namespace

void draw_editor_log(const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    if (!a_context.isProjectOpen || !a_state.isLogVisible)
    {
        return;
    }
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
    {
        return;
    }

    // 入力はログと分けて保持し、Enter ごとに次のコマンドを続けて入力できるようにする
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##EditorConsole", a_context.text("Command (help)", "コマンド (help)"),
                                 a_state.consoleCommand.data(), a_state.consoleCommand.size(),
                                 ImGuiInputTextFlags_EnterReturnsTrue))
    {
        a_state.consoleResponse = execute_console_command(a_state.consoleCommand.data(), a_context, a_state, a_actions);
        a_state.consoleCommand.front() = '\0';
        ImGui::SetKeyboardFocusHere(-1);
    }
    if (!a_state.consoleResponse.empty())
    {
        ImGui::TextWrapped("%s", a_state.consoleResponse.c_str());
    }

    // Host の最新メッセージを表示し、下端に収まらない内容も読み返せるようにする
    const auto show = [](const char *a_label, std::string_view a_value)
    {
        if (a_value.empty())
        {
            return;
        }
        ImGui::SeparatorText(a_label);
        ImGui::PushTextWrapPos();
        ImGui::TextUnformatted(a_value.data(), a_value.data() + a_value.size());
        ImGui::PopTextWrapPos();
    };
    show(a_context.text("Error", "エラー"), a_context.errorText);
    show(a_context.text("Notice", "通知"), a_context.noticeText);
    show(a_context.text("Script", "スクリプト"), a_context.script.statusText);
    if (!a_context.script.logHistory.empty() || a_context.script.droppedLogs)
    {
        ImGui::SeparatorText(a_context.text("Play log", "Play ログ"));
        if (a_context.script.droppedLogs)
        {
            ImGui::Text(a_context.text("%llu messages omitted", "%llu 件の通知を省略しました"),
                        static_cast<unsigned long long>(a_context.script.droppedLogs));
        }
        // 新しい通知を上に表示し、任意のメッセージ本文を書式文字列として解釈しない
        ImGui::PushTextWrapPos();
        for (auto it = a_context.script.logHistory.rbegin(); it != a_context.script.logHistory.rend(); ++it)
        {
            ImGui::TextUnformatted(it->c_str());
        }
        ImGui::PopTextWrapPos();
    }
    show(a_context.text("Build", "ビルド"), a_context.build.statusText);
    if (a_context.script.isWaitingForDebugger)
        ImGui::Text(a_context.text("Waiting for debugger (PID %u)", "デバッガーの接続待ち (PID %u)"),
                    static_cast<unsigned>(a_context.script.processId));
}
} // namespace cue
