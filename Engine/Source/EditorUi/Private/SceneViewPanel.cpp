#include "EditorUiPanels.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>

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
} // namespace

bool draw_scene_view(const EditorUiContext &a_context, std::vector<EditorAction> &a_actions)
{
    set_view_panel_position(a_context, false);
    PanelScope panel(a_context.text("Scene View##EditorSceneView", "シーンビュー###Scene View##EditorSceneView"),
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoScrollbar);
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
    if (!a_context.isSceneViewEnabled || a_context.sceneTextureId == 0)
    {
        ImGui::TextUnformatted(a_context.text("Scene View unavailable.", "シーンビューを利用できません。"));
        return false;
    }
    const bool isVisible = draw_view_image(a_context, a_context.sceneTextureId);
    if (isVisible)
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
