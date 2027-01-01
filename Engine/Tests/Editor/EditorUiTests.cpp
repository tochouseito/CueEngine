#include <EditorUi/EditorUi.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <imgui.h>
#include <imgui_internal.h>

#include <Assets/AssetCatalog.h>
#include <Assets/MaterialGraph.h>
#include <Editor/EditorApplication.h>
#include <Foundation/GamePointer.h>
#include <Math/Projection.h>
#include <Math/Quaternion.h>
#include <Math/Scalar.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <RenderData/AnimationController.h>
#include <RenderData/GameUi.h>
#include <Runtime/Components/SplineComponent.h>
#include <Scene/Prefab.h>
#include <SceneRuntime/NavigationBake.h>

#include "EditorTestSupport.h"

namespace
{
#define CUE_EDITOR_UI_CHECK(...)                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Editor UI test failed at line %d: %s\n", __LINE__, #__VA_ARGS__);                    \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief Native Window / Renderer なしで一 Frame の実 UI 入力と描画 Data を確定する
cue::Result<std::vector<cue::EditorAction>> frame(cue::EditorUi &a_ui, const cue::SceneDocument &a_document,
                                                  const cue::EditorUiContext &a_context)
{
    ImGui::NewFrame();
    auto result = a_ui.draw(a_document, a_context);
    ImGui::Render();
    return result;
}

/// @brief Document を一つも作らず、未選択 Editor の入力と描画だけを確定する
cue::Result<std::vector<cue::EditorAction>> empty_frame(cue::EditorUi &a_ui, const cue::EditorUiContext &a_context)
{
    ImGui::NewFrame();
    auto result = a_ui.draw(nullptr, a_context);
    ImGui::Render();
    return result;
}

/// @brief 名前入力と Transform 見出しの直後にある Scalar の中央を返す
float transform_field_y(const ImGuiWindow &a_inspector, int a_fieldIndex)
{
    return a_inspector.DC.CursorStartPos.y + (2 + a_fieldIndex) * ImGui::GetFrameHeightWithSpacing() +
           ImGui::GetFrameHeight() * 0.5f;
}

/// @brief 実メニューから UI エディターを開き、プレビュー上のドラッグを 1 回の編集として確定する
int test_game_ui_editor()
{
    unsigned ids = 0;
    auto app = cue::tests::editor_value(cue::EditorApplication::create(std::nullopt, cue::tests::editor_config(ids)));
    cue::GameUiElement button;
    button.kind = cue::GameUiElementKind::Button;
    button.size = {0.4f, 0.25f};
    button.anchor = {0.5f, 0.5f};
    button.text = "Select";
    const auto id = cue::tests::editor_value(app->add_game_ui("Select", button));
    auto ui = cue::tests::editor_value(cue::EditorUi::create());
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    cue::EditorUiContext display;
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {display.displayWidth, display.displayHeight};
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    const auto tick = [&]() { return frame(*ui, app->document(), display); };
    CUE_EDITOR_UI_CHECK(tick().has_value() && tick().has_value());
    auto *menu = ImGui::FindWindowByName("##MainMenuBar");
    CUE_EDITOR_UI_CHECK(menu && menu->Active);
    const auto &style = ImGui::GetStyle();
    const float x = menu->Pos.x + style.FramePadding.x + style.ItemSpacing.x * 5 + ImGui::CalcTextSize("File").x +
                    ImGui::CalcTextSize("Edit").x + ImGui::CalcTextSize("View").x * 0.5f;
    io.AddMousePosEvent(x, menu->Pos.y + menu->Size.y * 0.5f);
    CUE_EDITOR_UI_CHECK(tick().has_value());
    io.AddMouseButtonEvent(0, true);
    CUE_EDITOR_UI_CHECK(tick().has_value());
    io.AddMouseButtonEvent(0, false);
    CUE_EDITOR_UI_CHECK(tick().has_value());
    CUE_EDITOR_UI_CHECK(context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("UI Editor"));
    CUE_EDITOR_UI_CHECK(tick().has_value() && tick().has_value());
    auto *window = ImGui::FindWindowByName("UI Editor###GameUiEditor");
    CUE_EDITOR_UI_CHECK(window && window->Active);
    ImGui::FocusWindow(window);
    const auto center = window->InnerRect.GetCenter();
    io.AddMousePosEvent(center.x, center.y);
    CUE_EDITOR_UI_CHECK(tick().has_value());
    io.AddMouseButtonEvent(0, true);
    CUE_EDITOR_UI_CHECK(tick().has_value());
    io.AddMousePosEvent(center.x + 35, center.y);
    auto drag = tick();
    CUE_EDITOR_UI_CHECK(drag.has_value() && drag.try_value()->empty());
    io.AddMouseButtonEvent(0, false);
    const auto committed = tick();
    CUE_EDITOR_UI_CHECK(committed.has_value() && committed.try_value()->size() == 1);
    const auto &action = committed.try_value()->front();
    CUE_EDITOR_UI_CHECK(action.kind == cue::EditorActionKind::SetComponentValues && action.objectId == id);
    const auto *moved = std::get_if<cue::GameUiElement>(&action.componentValues);
    CUE_EDITOR_UI_CHECK(moved && moved->offset[0] > 0 && moved->offset[1] == 0 && moved->size == button.size);
    CUE_EDITOR_UI_CHECK(app->set_component_values(id, *moved).has_value() && app->undo().has_value() &&
                        cue::tests::editor_object(*app, id).gameUi == button);
    return 0;
}

/// @brief 実際の Inspector からグラフを開く。試験再生で正本を変えず、設定変更だけが Undo 対象になる
int test_animation_state_editor()
{
    unsigned ids = 0;
    auto app = cue::tests::editor_value(cue::EditorApplication::create(std::nullopt, cue::tests::editor_config(ids)));
    const auto id = cue::tests::editor_value(app->add_mesh_object("Actor", "21f20640-188e-4212-ba01-43431bd4fa9e"));
    auto mesh = *cue::tests::editor_object(*app, id).mesh;
    mesh.locomotion.emplace();
    CUE_EDITOR_UI_CHECK(app->set_component_values(id, mesh).has_value() && app->select_object(id).has_value());
    auto ui = cue::tests::editor_value(cue::EditorUi::create());
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    cue::EditorUiContext display;
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {display.displayWidth, display.displayHeight};
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    std::array<cue::AnimationClipDesc, 3> clips{{{"Rest", 1.0f}, {"Walk", 1.0f}, {"Run", 1.0f}}};
    display.canManageAssets = true;
    display.selectedModelClips = clips;
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    auto *inspector = ImGui::FindWindowByName("Inspector##EditorInspector");
    CUE_EDITOR_UI_CHECK(inspector);
    const auto section = ImHashStr(id.c_str(), 0, inspector->GetID("###InspectorMesh"));
    ImGui::ActivateItemByID(ImHashStr("Animation Editor...", 0, section));
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    const auto revision = app->document().revision();
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    auto *graph = ImGui::FindWindowByName("Animation Editor###AnimationEditor");
    CUE_EDITOR_UI_CHECK(graph && ui->has_animation_preview());
    auto snapshot = app->preview_snapshot(true);
    CUE_EDITOR_UI_CHECK(snapshot.has_value() && snapshot.try_value()->objects.size() == 1);
    auto &pose = snapshot.try_value()->objects[0].animation;
    ui->apply_animation_preview(*snapshot.try_value());
    CUE_EDITOR_UI_CHECK(pose && pose->elapsedSeconds > 0 && app->document().revision() == revision);

    // クリックによるノード追加は一度だけ発行し、Undo 後は元の 3 状態へ戻る
    ImGui::ActivateItemByID(graph->GetID("Add faster state"));
    auto actions = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(actions.has_value() && actions.try_value()->size() == 1);
    const auto &action = actions.try_value()->front();
    CUE_EDITOR_UI_CHECK(action.kind == cue::EditorActionKind::SetComponentValues && action.objectId == id);
    CUE_EDITOR_UI_CHECK(app->set_component_values(id, action.componentValues).has_value());
    CUE_EDITOR_UI_CHECK(cue::tests::editor_object(*app, id).mesh->locomotion->extraCount == 1);
    CUE_EDITOR_UI_CHECK(app->undo().has_value() && cue::tests::editor_object(*app, id).mesh->locomotion == mesh.locomotion);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    ImGui::ActivateItemByID(graph->GetID("Sync Walk / Run"));
    auto sync = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(sync.has_value() && sync.try_value()->size() == 1);
    CUE_EDITOR_UI_CHECK(app->set_component_values(id, sync.try_value()->front().componentValues).has_value());
    CUE_EDITOR_UI_CHECK(cue::tests::editor_object(*app, id).mesh->locomotion->synchronizeStride);

    // 実行中にグラフを開いても子プロセスの提出した姿勢を上書きしない
    display.isPlaying = true;
    display.playRender = snapshot.try_value();
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value() && !ui->has_animation_preview());
    return 0;
}

/// @brief 実 UI で共有定義を作成する。適用前は試験再生だけを更新し、共有・独立コピーと削除を検証する
int test_animation_controller_ui()
{
    unsigned ids = 0;
    auto app = cue::tests::editor_value(cue::EditorApplication::create(std::nullopt, cue::tests::editor_config(ids)));
    constexpr auto k_mesh = "21f20640-188e-4212-ba01-43431bd4fa9e";
    const auto id = cue::tests::editor_value(app->add_mesh_object("Actor", k_mesh));
    const auto second = cue::tests::editor_value(app->add_mesh_object("Actor 2", k_mesh));
    CUE_EDITOR_UI_CHECK(app->select_object(id).has_value());
    auto ui = cue::tests::editor_value(cue::EditorUi::create());
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(), &ImGui::DestroyContext);
    cue::EditorUiContext display;
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.DisplaySize = {2000, 1450};
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    const std::array<cue::AnimationClipDesc, 2> clips{{{"Idle", 1.0f}, {"Walk", 1.0f}}};
    display.canManageAssets = true;
    display.selectedModelClips = clips;
    const auto tick = [&]() { return frame(*ui, app->document(), display); };
    const auto click = [&](ImGuiID a_id)
    {
        ImGui::ActivateItemByID(a_id);
        return tick();
    };
    const auto edit = [&](ImGuiID a_id)
    {
        const auto actions = click(a_id);
        return actions.has_value() && actions.try_value()->empty();
    };
    const auto submit = [&](ImGuiID a_id, const std::string &a_object)
    {
        const auto actions = click(a_id);
        if (!actions.has_value() || actions.try_value()->size() != 1)
        {
            return false;
        }
        const auto &action = actions.try_value()->front();
        return action.kind == cue::EditorActionKind::SetAnimationController && action.objectId == a_object &&
               app->set_animation_controller(a_object, action.animationController).has_value();
    };
    CUE_EDITOR_UI_CHECK(tick().has_value() && tick().has_value());
    auto *inspector = ImGui::FindWindowByName("Inspector##EditorInspector");
    CUE_EDITOR_UI_CHECK(inspector);
    const auto section = ImHashStr(id.c_str(), 0, inspector->GetID("###InspectorMesh"));
    CUE_EDITOR_UI_CHECK(submit(ImHashStr("###NewController", 0, section), id));
    CUE_EDITOR_UI_CHECK(tick().has_value() && tick().has_value() && ui->has_animation_preview());
    auto *graph = ImGui::FindWindowByName("Animation Editor###AnimationEditor");
    CUE_EDITOR_UI_CHECK(graph);
    ImGui::SetWindowSize(graph, {900, 1240});
    const auto choose = [&](ImGuiID a_combo, const char *a_label)
    {
        if (!edit(a_combo) || context->OpenPopupStack.Size != 1 || !context->OpenPopupStack.back().Window)
        {
            return false;
        }
        return edit(context->OpenPopupStack.back().Window->GetID(a_label)) && context->OpenPopupStack.empty();
    };
    const auto revision = app->document().revision();
    for (const auto *kind : {"Float", "Int", "Bool", "Trigger"})
    {
        CUE_EDITOR_UI_CHECK(choose(graph->GetID("##AddParameter"), kind));
    }
    CUE_EDITOR_UI_CHECK(edit(graph->GetID("###AddState")) && edit(graph->GetID("###SetEntry")));
    CUE_EDITOR_UI_CHECK(edit(graph->GetID("2D Blend Tree")));
    CUE_EDITOR_UI_CHECK(choose(graph->GetID("##AddTransition"), "State1"));
    const auto edge = ImHashStr("##Transition", 0, graph->GetID("Edge0"));
    CUE_EDITOR_UI_CHECK(edit(ImHashStr("Exit Time", 0, edge)) && edit(ImHashStr("###AddCondition", 0, edge)));
    CUE_EDITOR_UI_CHECK(app->document().revision() == revision && ui->has_animation_preview());
    const auto apply = graph->GetID("###ApplyController");
    CUE_EDITOR_UI_CHECK(submit(apply, id));
    const auto asset = cue::tests::editor_object(*app, id).mesh->controller;
    CUE_EDITOR_UI_CHECK(asset && asset->states.size() == 2 && asset->entry == 1 && asset->states[1].points.size() == 2 &&
                        asset->parameters.size() == 5 && asset->parameters[3].kind == cue::AnimationParameterKind::Trigger &&
                        asset->transitions.size() == 1 && asset->transitions[0].exitTime == 1.0f &&
                        asset->transitions[0].conditions.size() == 1);
    CUE_EDITOR_UI_CHECK(tick().has_value() && app->select_object(second).has_value() && tick().has_value());
    const auto other = ImHashStr(second.c_str(), 0, inspector->GetID("###InspectorMesh"));
    CUE_EDITOR_UI_CHECK(edit(ImHashStr("##AnimationController", 0, other)) &&
                        context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    const auto choice = context->OpenPopupStack.back().Window->GetID(asset->id.c_str());
    CUE_EDITOR_UI_CHECK(submit(ImHashStr("###UseController", 0, choice), second));
    CUE_EDITOR_UI_CHECK(cue::tests::editor_object(*app, second).mesh->controller == asset);
    CUE_EDITOR_UI_CHECK(tick().has_value() && edit(graph->GetID("###RemoveState")) && submit(apply, second));
    const auto updated = cue::tests::editor_object(*app, id).mesh->controller;
    CUE_EDITOR_UI_CHECK(updated && updated->states.size() == 1 && updated->entry == 0 && updated->transitions.empty() &&
                        cue::tests::editor_object(*app, second).mesh->controller == updated);
    CUE_EDITOR_UI_CHECK(tick().has_value() && submit(ImHashStr("###CopyController", 0, other), second));
    const auto independent = cue::tests::editor_object(*app, second).mesh->controller;
    CUE_EDITOR_UI_CHECK(independent && independent->id != updated->id && independent->states == updated->states);
    display.isPlaying = true;
    CUE_EDITOR_UI_CHECK(tick().has_value() && !ui->has_animation_preview());
    return 0;
}

/// @brief 実 Inspector から Bake と消去を要求し、未変更の Frame ではモデルを再取得しない
int test_navigation_bake_ui()
{
    unsigned ids = 0;
    auto app = cue::tests::editor_value(cue::EditorApplication::create(std::nullopt, cue::tests::editor_config(ids)));
    constexpr auto k_modelId = "1b74288c-50a4-40e5-a0a2-7928a27dd2f3";
    const auto id = cue::tests::editor_value(app->add_mesh_object("Floor", k_modelId));
    CUE_EDITOR_UI_CHECK(app->select_object(id).has_value() &&
                        app->add_component(id, cue::EditorComponentKind::Navigation).has_value());
    cue::NavigationSettings settings;
    settings.source = cue::NavigationSource::StaticMesh;
    CUE_EDITOR_UI_CHECK(app->set_component_values(id, settings).has_value());
    auto ui = cue::tests::editor_value(cue::EditorUi::create());
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    cue::EditorUiContext display;
    display.canManageAssets = true;
    unsigned loads = 0;
    display.navigationModel = [&](std::string_view)
    {
        ++loads;
        return cue::Result<std::shared_ptr<const cue::ModelResource>>::failure(
            {cue::ErrorCategory::InvalidArgument, "Test.missing_mesh"});
    };
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1920, 1440};
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    const auto tick = [&]() { return frame(*ui, app->document(), display); };
    CUE_EDITOR_UI_CHECK(tick().has_value() && tick().has_value() && loads == 1);
    auto *inspector = ImGui::FindWindowByName("Inspector##EditorInspector");
    CUE_EDITOR_UI_CHECK(inspector);
    ImGui::SetWindowSize(inspector, {540, 1180});
    const auto section = inspector->GetID("###InspectorNavigation");
    const auto click = [&](const char *a_name)
    {
        ImGui::ActivateItemByID(ImHashStr(a_name, 0, section));
        return tick();
    };
    CUE_EDITOR_UI_CHECK(click("###RefreshNav").has_value() && loads == 2);
    settings.source = cue::NavigationSource::Box;
    settings.halfExtents = {8.0f, 0.1f, 8.0f};
    CUE_EDITOR_UI_CHECK(app->set_component_values(id, settings).has_value() && tick().has_value());
    const auto bake = click("###BakeNav");
    CUE_EDITOR_UI_CHECK(bake.has_value() && bake.try_value()->size() == 1 &&
                        bake.try_value()->front().kind == cue::EditorActionKind::BakeNavigation);
    auto tiles = cue::bake_scene_navigation(app->document().scene().descriptor());
    CUE_EDITOR_UI_CHECK(tiles.has_value() && app->set_navigation_bake(*tiles.try_value()).has_value() && tick().has_value());
    const auto clear = click("###ClearNavBake");
    CUE_EDITOR_UI_CHECK(clear.has_value() && clear.try_value()->size() == 1 &&
                        clear.try_value()->front().kind == cue::EditorActionKind::ClearNavigationBake);
    CUE_EDITOR_UI_CHECK(app->set_navigation_bake({}).has_value() && app->undo().has_value() &&
                        app->document().scene().descriptor().navigationBake == *tiles.try_value());
    settings.role = cue::NavigationRole::Link;
    settings.linkKind = cue::NavigationLinkKind::Door;
    settings.connectionGroup = 7;
    settings.destination = {5, 0, 3};
    CUE_EDITOR_UI_CHECK(app->set_component_values(id, settings).has_value() && tick().has_value());
    const auto oneWay = click("##NavBothWays");
    CUE_EDITOR_UI_CHECK(oneWay.has_value() && oneWay.try_value()->size() == 1);
    const auto &action = oneWay.try_value()->front();
    const auto *link = std::get_if<cue::NavigationSettings>(&action.componentValues);
    CUE_EDITOR_UI_CHECK(action.kind == cue::EditorActionKind::SetComponentValues && action.objectId == id &&
                        link && !link->bidirectional && link->connectionGroup == 7 &&
                        link->linkKind == cue::NavigationLinkKind::Door && link->destination == settings.destination);
    display.isPlayBusy = true;
    const auto blocked = click("###BakeNav");
    CUE_EDITOR_UI_CHECK(blocked.has_value() && blocked.try_value()->empty());
    return 0;
}

/// @brief Camera の数値入力を正本へ渡し、投影の検証、履歴、保存後の Game View を確認する
int test_camera_inspector_ui()
{
    unsigned ids = 0;
    auto app = cue::tests::editor_value(cue::EditorApplication::create(std::nullopt, cue::tests::editor_config(ids)));
    const auto objectId = app->document().scene().descriptor().objects.front().objectId;
    CUE_EDITOR_UI_CHECK(app->select_object(objectId).has_value());
    auto ui = cue::tests::editor_value(cue::EditorUi::create());
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    cue::EditorUiContext display;
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {display.displayWidth, display.displayHeight};
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    auto *inspector = ImGui::FindWindowByName("Inspector##EditorInspector");
    CUE_EDITOR_UI_CHECK(inspector != nullptr);
    const auto cameraId = ImHashStr(objectId.c_str(), 0, inspector->GetID("###InspectorCamera"));

    // 文字入力中には正本を更新せず、Enter で検証対象の変更を一つだけ送る
    const auto edit = [&](const char *a_field, const char *a_text, bool a_isValid)
    {
        ImGui::ActivateItemByID(ImHashStr(a_field, 0, cameraId));
        CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
        io.AddInputCharactersUTF8(a_text);
        const auto typing = frame(*ui, app->document(), display);
        CUE_EDITOR_UI_CHECK(typing.has_value() && typing.try_value()->empty());
        io.AddKeyEvent(ImGuiKey_Enter, true);
        const auto actions = frame(*ui, app->document(), display);
        CUE_EDITOR_UI_CHECK(actions.has_value() && actions.try_value()->size() == 1);
        const auto &action = actions.try_value()->front();
        CUE_EDITOR_UI_CHECK(action.kind == cue::EditorActionKind::SetComponentValues && action.objectId == objectId);
        CUE_EDITOR_UI_CHECK(app->set_component_values(action.objectId, action.componentValues).has_value() == a_isValid);
        io.AddKeyEvent(ImGuiKey_Enter, false);
        CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
        return 0;
    };
    CUE_EDITOR_UI_CHECK(edit("##CameraVerticalFov", "50", true) == 0);
    CUE_EDITOR_UI_CHECK(edit("##CameraNearClip", "0.25", true) == 0);
    CUE_EDITOR_UI_CHECK(edit("##CameraFarClip", "200", true) == 0);
    const auto revision = app->document().revision();
    CUE_EDITOR_UI_CHECK(edit("##CameraVerticalFov", "180", false) == 0);
    CUE_EDITOR_UI_CHECK(edit("##CameraNearClip", "0", false) == 0);
    CUE_EDITOR_UI_CHECK(edit("##CameraFarClip", "0.25", false) == 0);
    CUE_EDITOR_UI_CHECK(app->document().revision() == revision);
    CUE_EDITOR_UI_CHECK(app->undo().has_value());
    CUE_EDITOR_UI_CHECK(cue::tests::editor_object(*app, objectId).camera->farClip == cue::SceneCameraDescriptor{}.farClip);
    CUE_EDITOR_UI_CHECK(app->redo().has_value());

    // 投影設定が同じでも経路だけの編集を履歴に残し、開始距離とロールを実際の入力欄で変更する
    const auto pathId = cue::tests::editor_value(app->add_cube());
    CUE_EDITOR_UI_CHECK(app->add_component(pathId, cue::EditorComponentKind::Spline).has_value());
    const auto targetId = cue::tests::editor_value(app->add_cube());
    CUE_EDITOR_UI_CHECK(app->select_object(objectId).has_value());
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    const auto choose = [&](const char *a_widget, const std::string &a_id)
    {
        ImGui::ActivateItemByID(ImHashStr(a_widget, 0, cameraId));
        CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
        auto *combo = ImGui::FindWindowByName("##Combo_00");
        CUE_EDITOR_UI_CHECK(combo && combo->Active);
        const auto seed = ImHashStr(a_id.c_str(), 0, combo->ID);
        const auto &name = cue::tests::editor_object(*app, a_id).name;
        ImGui::ActivateItemByID(ImHashStr(name.c_str(), 0, seed));
        const auto actions = frame(*ui, app->document(), display);
        CUE_EDITOR_UI_CHECK(actions.has_value() && actions.try_value()->size() == 1);
        const auto &action = actions.try_value()->front();
        CUE_EDITOR_UI_CHECK(action.kind == cue::EditorActionKind::SetComponentValues && action.objectId == objectId);
        CUE_EDITOR_UI_CHECK(app->set_component_values(objectId, action.componentValues).has_value());
        CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
        return 0;
    };
    CUE_EDITOR_UI_CHECK(choose("##CameraSpline", pathId) == 0);
    CUE_EDITOR_UI_CHECK(app->undo().has_value() && !cue::tests::editor_object(*app, objectId).camera->rail);
    CUE_EDITOR_UI_CHECK(app->redo().has_value() && frame(*ui, app->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(choose("##CameraLookAt", targetId) == 0);
    auto camera = *cue::tests::editor_object(*app, objectId).camera;
    CUE_EDITOR_UI_CHECK(camera.rail && camera.rail->splineId == pathId && camera.rail->lookAtId == targetId);
    camera.rail->settings = {0, 1, {1, 2, 3}, false, 0};
    CUE_EDITOR_UI_CHECK(app->set_component_values(objectId, camera).has_value());
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(edit("##CameraStartDistance", "0.5", true) == 0);
    CUE_EDITOR_UI_CHECK(edit("##CameraPlaybackSpeed", "2", true) == 0);
    CUE_EDITOR_UI_CHECK(edit("##CameraPlaybackSpeed", "-1", false) == 0);
    CUE_EDITOR_UI_CHECK(edit("##CameraRoll", "-15", true) == 0);
    camera.rail->settings = {0.5f, 2, {1, 2, 3}, false, -15};
    CUE_EDITOR_UI_CHECK(cue::tests::editor_object(*app, objectId).camera == camera);

    // Play の開始準備中は表示していても投影の編集を受け付けない
    display.isPlayBusy = true;
    ImGui::ActivateItemByID(ImHashStr("##CameraNearClip", 0, cameraId));
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    io.AddInputCharactersUTF8("0.5");
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    io.AddKeyEvent(ImGuiKey_Enter, true);
    const auto blocked = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(blocked.has_value() && blocked.try_value()->empty());
    io.AddKeyEvent(ImGuiKey_Enter, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());

    cue::tests::EditorMemoryFiles files;
    const auto path = cue::tests::editor_value(cue::Path::create("/Content/Scenes/Camera.cuescene"));
    CUE_EDITOR_UI_CHECK(app->save_scene(files, path).has_value() && app->open_scene(files, path).has_value());
    CUE_EDITOR_UI_CHECK(cue::tests::editor_object(*app, objectId).camera == camera);
    CUE_EDITOR_UI_CHECK(app->select_game_view_camera(objectId).has_value());
    const auto view = cue::tests::editor_value(app->preview_snapshot(false, cue::EditorPreviewCamera::GameView));
    CUE_EDITOR_UI_CHECK(view.camera && view.camera->verticalFovRadians == cue::math::degrees_to_radians(50.0f) &&
                        view.camera->nearClip == 0.25f && view.camera->farClip == 200.0f);
    return 0;
}

/// @brief 子からの配置元表示、旧形式での警告と原本欠損を Inspector の実出力で区別する
int test_prefab_source_ui()
{
    using namespace cue;
    using namespace cue::tests;
    constexpr auto prefab = "33700000-0000-4000-8000-000000000020";
    SceneObjectDescriptor legacy{.objectId = "33700000-0000-4000-8000-000000000021", .name = "Legacy"};
    legacy.prefabSourceId = prefab;
    SceneObjectDescriptor child{.objectId = "33700000-0000-4000-8000-000000000022", .name = "Gun"};
    child.prefabLink = PrefabObjectLink{"33700000-0000-4000-8000-000000000023",
                                        prefab,
                                        "33700000-0000-4000-8000-000000000024",
                                        {PrefabComponentKind::Transform}};
    auto linked = child;
    linked.objectId = "33800000-0000-4000-8000-000000000001";
    linked.prefabLink->placementId = "33800000-0000-4000-8000-000000000002";
    const auto source = editor_value(Prefab::parse(
        "prefabVersion=1\nprefabId=33700000-0000-4000-8000-000000000020\nname=Ship\n"
        "[object 33700000-0000-4000-8000-000000000024]\nname=Gun\n"));
    linked.prefabLink->baseline = editor_value(source.capture_revision());
    auto scene = editor_value(Scene::create(
        {.sceneId = "33700000-0000-4000-8000-000000000025", .name = "Scene", .objects = {legacy, child, linked}}));
    auto app = editor_value(EditorApplication::create(std::move(scene)));
    auto ui = editor_value(EditorUi::create());
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    EditorUiContext display;
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {display.displayWidth, display.displayHeight};
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    const auto inspect = [&](const std::string &a_id)
    {
        if (!app->select_object(a_id).has_value())
        {
            return std::string{};
        }
        ImGui::NewFrame();
        ImGui::LogToBuffer();
        auto drawn = ui->draw(app->document(), display);
        std::string text(context->LogBuffer.c_str());
        ImGui::LogFinish();
        ImGui::Render();
        return drawn.has_value() ? text : std::string{};
    };
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(inspect(child.objectId).find("Missing Prefab") != std::string::npos);
    const std::array references{EditorScriptReferenceChoice{ScriptPropertyKind::Prefab, prefab, "Ship.cueprefab",
                                                            ScriptAssetKind::Any,
                                                            editor_value(Path::create("/Content/Ship.cueprefab"))}};
    display.scriptReferences = references;
    const auto known = inspect(child.objectId);
    CUE_EDITOR_UI_CHECK(known.find("Ship.cueprefab") != std::string::npos &&
                        known.find("Legacy placement") == std::string::npos);
    CUE_EDITOR_UI_CHECK(inspect(legacy.objectId).find("Legacy placement") != std::string::npos);
    CUE_EDITOR_UI_CHECK(known.find("No original values") != std::string::npos);
    display.canManageAssets = true;
    CUE_EDITOR_UI_CHECK(inspect(linked.objectId).find("Update all in this Scene") != std::string::npos);
    auto *inspector = ImGui::FindWindowByName("Inspector##EditorInspector");
    CUE_EDITOR_UI_CHECK(inspector != nullptr);
    ImGui::ActivateItemByID(inspector->GetID("Edit source Prefab"));
    const auto open = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(open.has_value() && open.try_value()->size() == 1 &&
                        open.try_value()->front().kind == EditorActionKind::OpenAssetScene &&
                        open.try_value()->front().assetPath.utf8() == "/Content/Ship.cueprefab");
    auto *hierarchy = ImGui::FindWindowByName("Hierarchy###Objects##EditorObjects");
    CUE_EDITOR_UI_CHECK(hierarchy);
    ImGui::ActivateItemByID(hierarchy->GetID("Update all Prefabs"));
    const auto updateAll = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(updateAll.has_value() && updateAll.try_value()->size() == 1 &&
                        updateAll.try_value()->front().kind == EditorActionKind::UpdateAllPrefabs);
    // Prefab 編集中は内側の配置を直接更新する。通常の Scene 表示に戻しても項目を混同しない
    display.isEditingPrefab = true;
    CUE_EDITOR_UI_CHECK(inspect(linked.objectId).find("Update linked parts in this Prefab") != std::string::npos);
    ImGui::ActivateItemByID(inspector->GetID("Update linked parts in this Prefab"));
    auto nested = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(nested.has_value() && nested.try_value()->size() == 1 &&
                        nested.try_value()->front().kind == EditorActionKind::UpdatePrefab &&
                        nested.try_value()->front().objectId == linked.objectId);
    display.isEditingPrefab = false;
    const auto button = inspector->GetID("Update all in this Scene");
    display.isPlayBusy = true;
    ImGui::ActivateItemByID(button);
    auto blocked = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(blocked.has_value() && blocked.try_value()->empty());
    display.isPlayBusy = false;
    ImGui::ActivateItemByID(button);
    auto clicked = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(clicked.has_value() && clicked.try_value()->size() == 1);
    const auto &action = clicked.try_value()->front();
    CUE_EDITOR_UI_CHECK(action.kind == EditorActionKind::UpdatePrefab && action.objectId == linked.objectId &&
                        action.assetPath.utf8() == "/Content/Ship.cueprefab");
    // 影響範囲を確認するまでは操作を発行しない。取消後の再選択で一度だけ確定する
    CUE_EDITOR_UI_CHECK(app->rename_object(linked.objectId, "Changed").has_value());
    ImGui::ActivateItemByID(inspector->GetID("Overrides...###Overrides"));
    auto opened = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(opened.has_value() && opened.try_value()->empty() && !context->OpenPopupStack.empty());
    auto *modal = context->OpenPopupStack.back().Window;
    CUE_EDITOR_UI_CHECK(modal && frame(*ui, app->document(), display).has_value());
    ImGui::ActivateItemByID(modal->GetID("Apply All###ApplyAll"));
    auto pending = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(pending.has_value() && pending.try_value()->empty());
    ImGui::ActivateItemByID(modal->GetID("Cancel###CancelPrefab"));
    auto cancelled = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(cancelled.has_value() && cancelled.try_value()->empty() && !context->OpenPopupStack.empty());
    ImGui::ActivateItemByID(modal->GetID("Unpack###Unpack"));
    auto unpack = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(unpack.has_value() && unpack.try_value()->empty());
    ImGui::ActivateItemByID(modal->GetID("Confirm###ConfirmPrefab"));
    auto confirmed = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(confirmed.has_value() && confirmed.try_value()->size() == 1);
    const auto &request = confirmed.try_value()->front();
    CUE_EDITOR_UI_CHECK(request.kind == EditorActionKind::EditPrefab && request.objectId == linked.objectId &&
                        request.prefabEdit.placementId == linked.prefabLink->placementId &&
                        request.prefabEdit.revision == app->document().revision() &&
                        request.prefabEdit.operation == PrefabOperation::Unpack && !request.prefabEdit.item);
    const std::array duplicate{references[0], references[0]};
    display.scriptReferences = duplicate;
    CUE_EDITOR_UI_CHECK(inspect(linked.objectId).find("Duplicate Prefab ID") != std::string::npos);

    // 派生型の差分は編集先と直近の継承元を示し、誤って基底を上書きする操作を出さない
    display.scriptReferences = references;
    display.isEditingPrefab = true;
    linked.name = "Elite";
    auto variant = editor_value(Scene::create({.sceneId = "34100000-0000-4000-8000-000000000001",
                                               .name = "Elite",
                                               .objects = {linked},
                                               .prefabBasePlacementId = linked.prefabLink->placementId}));
    app = editor_value(EditorApplication::create(std::move(variant)));
    CUE_EDITOR_UI_CHECK(inspect(linked.objectId).find("Update from base Prefab") != std::string::npos);
    ImGui::ActivateItemByID(inspector->GetID("Overrides...###Overrides"));
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value() && !context->OpenPopupStack.empty());
    const auto inherited = inspect(linked.objectId);
    CUE_EDITOR_UI_CHECK(
        inherited.find("Base Prefab") != std::string::npos && inherited.find("Ship.cueprefab") != std::string::npos &&
        inherited.find("Elite") != std::string::npos && inherited.find("Revert All") != std::string::npos &&
        inherited.find("Apply All") == std::string::npos && inherited.find("Unpack") == std::string::npos);

    // 実際に開いたファイル名を積み、親と元の Scene のどちらへも通常の切替要求で戻る
    unsigned ids = 0;
    EditorMemoryFiles files;
    app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    ui->reset();
    const auto entry = editor_value(Path::create("/Content/Scenes/Test.cuescene"));
    const auto part = editor_value(Path::create("/Content/Weapon.cueprefab"));
    files.entries["/Content/Ship.cueprefab"].text = editor_value(source.serialize());
    files.entries[part.utf8()].text = "prefabVersion=1\nprefabId=34200000-0000-4000-8000-000000000001\nname=Weapon\n"
                                      "[object 34200000-0000-4000-8000-000000000002]\nname=Barrel\n";
    CUE_EDITOR_UI_CHECK(app->save_scene(files, entry).has_value() &&
                        app->open_scene(files, references.front().path).has_value() &&
                        app->open_scene(files, part).has_value());
    display.prefabTrail = app->prefab_trail();
    CUE_EDITOR_UI_CHECK(inspect("34200000-0000-4000-8000-000000000002").find("Weapon.cueprefab") != std::string::npos);
    for (const auto label : {"Back", "Back to Scene"})
    {
        ImGui::ActivateItemByID(hierarchy->GetID(label));
        const auto back = frame(*ui, app->document(), display);
        CUE_EDITOR_UI_CHECK(back.has_value() && back.try_value()->size() == 1 &&
                            back.try_value()->front().kind == EditorActionKind::OpenAssetScene &&
                            back.try_value()->front().assetPath.utf8() ==
                                (std::string_view(label) == "Back" ? references.front().path.utf8() : entry.utf8()));
    }
    return 0;
}

/// @brief Inspector の追加 Popup が編集対象 ID を保持し、Play 準備中は開かないことを確認する
int test_add_component_ui()
{
    unsigned ids = 0;
    auto created = cue::EditorApplication::create(std::nullopt, cue::tests::editor_config(ids));
    CUE_EDITOR_UI_CHECK(created.has_value());
    auto app = created.take_value();
    const auto objectId = app->document().scene().descriptor().objects.front().objectId;
    CUE_EDITOR_UI_CHECK(app->select_object(objectId).has_value());
    auto uiResult = cue::EditorUi::create();
    CUE_EDITOR_UI_CHECK(uiResult.has_value());
    auto ui = uiResult.take_value();
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    cue::EditorUiContext display;
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {display.displayWidth, display.displayHeight};
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    auto *inspector = ImGui::FindWindowByName("Inspector##EditorInspector");
    CUE_EDITOR_UI_CHECK(inspector != nullptr);
    const auto buttonId = ImHashStr("###AddComponent", 0, inspector->GetID(objectId.c_str()));

    display.isPlayBusy = true;
    ImGui::ActivateItemByID(buttonId);
    auto blocked = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(blocked.has_value() && blocked.try_value()->empty() && context->OpenPopupStack.empty());

    display.isPlayBusy = false;
    ImGui::ActivateItemByID(buttonId);
    auto opened = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(opened.has_value() && opened.try_value()->empty() && context->OpenPopupStack.Size == 1);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    auto *popup = context->OpenPopupStack.back().Window;
    CUE_EDITOR_UI_CHECK(popup != nullptr);
    ImGui::ActivateItemByID(popup->GetID("Mesh (Cube)"));
    auto picked = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(picked.has_value() && picked.try_value()->size() == 1);
    const auto &action = picked.try_value()->front();
    CUE_EDITOR_UI_CHECK(action.kind == cue::EditorActionKind::AddComponent && action.objectId == objectId &&
                        action.component == cue::EditorComponentKind::Mesh);
    CUE_EDITOR_UI_CHECK(app->add_component(action.objectId, action.component).has_value());
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    const auto transformHeader = inspector->GetID("###InspectorTransform");
    const auto meshHeader = inspector->GetID("###InspectorMesh");
    // Transform と Mesh の開閉を別々に切り替え、両方を同時に開けることを確認する
    ImGui::ActivateItemByID(transformHeader);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(inspector->StateStorage.GetInt(transformHeader, -1) == 0);
    ImGui::ActivateItemByID(meshHeader);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(inspector->StateStorage.GetInt(meshHeader, -1) == 0);
    ImGui::ActivateItemByID(transformHeader);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(inspector->StateStorage.GetInt(transformHeader, -1) == 1 &&
                        inspector->StateStorage.GetInt(meshHeader, -1) == 0);
    ImGui::ActivateItemByID(meshHeader);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(inspector->StateStorage.GetInt(transformHeader, -1) == 1 &&
                        inspector->StateStorage.GetInt(meshHeader, -1) == 1);

    cue::math::floatTransform moved;
    moved.position.x = 3.0f;
    CUE_EDITOR_UI_CHECK(app->set_transform(objectId, moved).has_value());
    const auto transformMenu = ImHashStr("...##ComponentValues", 0, ImHashStr(objectId.c_str(), 0, transformHeader));
    const auto chooseValueOperation = [&](const char *a_label)
    {
        ImGui::ActivateItemByID(transformMenu);
        auto actions = frame(*ui, app->document(), display);
        if (!actions.has_value() || !actions.try_value()->empty() || context->OpenPopupStack.empty() ||
            !context->OpenPopupStack.back().Window)
        {
            return actions;
        }
        ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID(a_label));
        return frame(*ui, app->document(), display);
    };
    auto copied = chooseValueOperation("Copy Values");
    CUE_EDITOR_UI_CHECK(copied.has_value() && copied.try_value()->empty() && context->OpenPopupStack.empty());
    auto reset = chooseValueOperation("Reset Values");
    CUE_EDITOR_UI_CHECK(reset.has_value() && reset.try_value()->size() == 1);
    const auto &resetAction = reset.try_value()->front();
    CUE_EDITOR_UI_CHECK(resetAction.kind == cue::EditorActionKind::SetComponentValues && resetAction.objectId == objectId);
    CUE_EDITOR_UI_CHECK(std::get<cue::math::floatTransform>(resetAction.componentValues).position.x == 0.0f);
    CUE_EDITOR_UI_CHECK(app->set_component_values(resetAction.objectId, resetAction.componentValues).has_value());
    auto pasted = chooseValueOperation("Paste Values");
    CUE_EDITOR_UI_CHECK(pasted.has_value() && pasted.try_value()->size() == 1);
    const auto &pasteAction = pasted.try_value()->front();
    CUE_EDITOR_UI_CHECK(pasteAction.kind == cue::EditorActionKind::SetComponentValues && pasteAction.objectId == objectId);
    CUE_EDITOR_UI_CHECK(std::get<cue::math::floatTransform>(pasteAction.componentValues).position.x == 3.0f);

    // 必須の Transform には × がなく、Mesh の × だけが削除要求を送る
    ImGui::ActivateItemByID(ImHashStr("#CLOSE", 0, transformHeader));
    const auto kept = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(kept.has_value() && kept.try_value()->empty());
    ImGui::ActivateItemByID(ImHashStr("#CLOSE", 0, meshHeader));
    const auto removed = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(removed.has_value() && removed.try_value()->size() == 1);
    const auto &removeAction = removed.try_value()->front();
    CUE_EDITOR_UI_CHECK(removeAction.kind == cue::EditorActionKind::RemoveComponent &&
                        removeAction.objectId == objectId && removeAction.component == cue::EditorComponentKind::Mesh);
    CUE_EDITOR_UI_CHECK(app->remove_component(objectId, removeAction.component).has_value());

    // Bar へ切り替えても以前の文字列は保持し、Label でだけ文字欄を有効にする
    CUE_EDITOR_UI_CHECK(app->add_component(objectId, cue::EditorComponentKind::GameUi).has_value());
    cue::GameUiElement widget;
    widget.kind = cue::GameUiElementKind::Bar;
    widget.text = "HP";
    CUE_EDITOR_UI_CHECK(app->set_component_values(objectId, widget).has_value());
    ImGui::ActivateItemByID(transformHeader);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    const auto section = ImHashStr(objectId.c_str(), 0, inspector->GetID("###InspectorGameUi"));
    const auto field = ImHashStr("##GameUiText", 0, section);
    ImGui::ActivateItemByID(field);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value() && context->ActiveId != field);
    widget = *app->document().scene().descriptor().objects.front().gameUi;
    CUE_EDITOR_UI_CHECK(widget.text == "HP");
    widget.kind = cue::GameUiElementKind::Label;
    CUE_EDITOR_UI_CHECK(app->set_component_values(objectId, widget).has_value());
    ImGui::ActivateItemByID(field);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value() && context->ActiveId == field);
    return 0;
}

/// @brief 実際に描画された画像の矩形を集計し、余白を含むウィンドウ矩形と区別する
ImRect texture_bounds(const ImGuiWindow &a_window, ImTextureID a_texture)
{
    ImRect bounds{ImVec2{FLT_MAX, FLT_MAX}, ImVec2{-FLT_MAX, -FLT_MAX}};
    const auto &drawList = *a_window.DrawList;
    for (const auto &command : drawList.CmdBuffer)
    {
        if (command.GetTexID() == a_texture)
        {
            for (unsigned index = 0; index < command.ElemCount; ++index)
            {
                bounds.Add(drawList.VtxBuffer[command.VtxOffset + drawList.IdxBuffer[command.IdxOffset + index]].pos);
            }
        }
    }
    return bounds;
}

/// @brief 指定した画像が描画対象に含まれるかを確認する
bool has_texture(ImTextureID a_texture)
{
    const auto *data = ImGui::GetDrawData();
    if (!data || !data->Valid)
        return false;
    for (const auto *list : data->CmdLists)
        for (const auto &command : list->CmdBuffer)
            if (command.GetTexID() == a_texture && command.ElemCount != 0)
                return true;
    return false;
}

/// @brief Hierarchy の最下部付近まで交互色が描かれているか確認する
bool has_hierarchy_bottom_stripe(const ImGuiWindow &a_window)
{
    const auto alternate = ImGui::GetColorU32(ImGuiCol_TableRowBgAlt);
    const float rowHeight = ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2;
    const float bottomRows = a_window.InnerClipRect.Max.y - rowHeight * 2;
    const auto &vertices = a_window.DrawList->VtxBuffer;
    return std::any_of(vertices.begin(), vertices.end(), [alternate, bottomRows](const ImDrawVert &a_vertex) {
        return a_vertex.col == alternate && a_vertex.pos.y >= bottomRows;
    });
}

/// @brief Scene / World / Document が存在しなくても開く要求だけを構築できることを確認する
int test_unselected_editor()
{
    auto uiResult = cue::EditorUi::create();
    CUE_EDITOR_UI_CHECK(uiResult.has_value());
    auto ui = uiResult.take_value();
    cue::EditorUiContext display;
    display.sceneTextureId = 0xCE002;
    // 旧表示値が混入しても、Document のない Frame は編集や保存確認へ進まない
    display.canPlay = true;
    display.script.canBuild = true;
    display.isUnsavedConfirmationRequested = true;
    CUE_EDITOR_UI_CHECK(!ui->draw(nullptr, display).has_value());
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    CUE_EDITOR_UI_CHECK(context != nullptr);
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.DisplaySize = {display.displayWidth, display.displayHeight};
    io.DeltaTime = 1.0f / 60.0f;
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    auto idle = empty_frame(*ui, display);
    CUE_EDITOR_UI_CHECK(idle.has_value() && idle.try_value()->empty());
    CUE_EDITOR_UI_CHECK(!has_texture(static_cast<ImTextureID>(display.sceneTextureId)));
    CUE_EDITOR_UI_CHECK(!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
    for (const char *name : {"Hierarchy###Objects##EditorObjects", "Inspector##EditorInspector",
                             "Scene View##EditorSceneView", "##MainMenuBar", "Status##EditorStatus"})
    {
        const auto *panel = ImGui::FindWindowByName(name);
        CUE_EDITOR_UI_CHECK(panel && panel->Active);
    }
    const auto *emptyHierarchy = ImGui::FindWindowByName("Hierarchy###Objects##EditorObjects");
    CUE_EDITOR_UI_CHECK(emptyHierarchy && has_hierarchy_bottom_stripe(*emptyHierarchy));
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(ImGuiMod_Shift, true);
    io.AddKeyEvent(ImGuiKey_O, true);
    auto open = empty_frame(*ui, display);
    CUE_EDITOR_UI_CHECK(open.has_value() && open.try_value()->size() == 1);
    CUE_EDITOR_UI_CHECK(open.try_value()->front().kind == cue::EditorActionKind::OpenProject);
    io.AddKeyEvent(ImGuiKey_O, false);
    io.AddKeyEvent(ImGuiMod_Shift, false);
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    io.AddKeyEvent(ImGuiKey_S, true);
    auto save = empty_frame(*ui, display);
    CUE_EDITOR_UI_CHECK(save.has_value() && save.try_value()->empty());
    io.AddKeyEvent(ImGuiKey_S, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());

    // 実クリップボードを上書きせず、クリックで ImGui が渡す内容を受け取る
    std::string copied;
    auto &platform = ImGui::GetPlatformIO();
    platform.Platform_ClipboardUserData = &copied;
    platform.Platform_SetClipboardTextFn = [](ImGuiContext *, const char *a_text)
    {
        *static_cast<std::string *>(ImGui::GetPlatformIO().Platform_ClipboardUserData) = a_text;
    };
    const std::string error = "ビルド失敗: " + std::string(320, 'x') + "\n詳細 (copy ends here)tail";
    display.errorText = std::string_view(error).substr(0, error.size() - 4);
    display.noticeText = "Build completed";
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    const auto *status = ImGui::FindWindowByName("Status##EditorStatus");
    CUE_EDITOR_UI_CHECK(status && status->Active);
    const auto start = status->DC.CursorStartPos;
    io.AddMousePosEvent(start.x + 6, start.y + ImGui::GetTextLineHeight() * 0.5f);
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    io.AddMouseButtonEvent(0, true);
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    io.AddMouseButtonEvent(0, false);
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    CUE_EDITOR_UI_CHECK(copied == display.errorText);

    display.errorText = {};
    io.AddMouseButtonEvent(0, true);
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    io.AddMouseButtonEvent(0, false);
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    CUE_EDITOR_UI_CHECK(copied == display.noticeText);

    // Project 未選択でも Edit Menu から環境設定を開ける
    display.noticeText = {};
    const auto *hierarchy = ImGui::FindWindowByName("Objects##EditorObjects");
    CUE_EDITOR_UI_CHECK(hierarchy && hierarchy->Active);
    const auto position = hierarchy->Pos;
    const auto *menuBar = ImGui::FindWindowByName("##MainMenuBar");
    CUE_EDITOR_UI_CHECK(menuBar && menuBar->Active);
    const auto &style = ImGui::GetStyle();
    const float editX = menuBar->Pos.x + style.FramePadding.x + style.ItemSpacing.x * 3 +
                        ImGui::CalcTextSize("File").x + ImGui::CalcTextSize("Edit").x * 0.5f;
    int graphicsDraws = 0;
    display.drawGraphicsPreferences = [&graphicsDraws] {
        ++graphicsDraws;
        ImGui::TextUnformatted("Graphics settings fixture");
        return cue::Result<void>::success();
    };
    io.AddMousePosEvent(editX, menuBar->Pos.y + menuBar->Size.y * 0.5f);
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    io.AddMouseButtonEvent(0, true);
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    io.AddMouseButtonEvent(0, false);
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    const auto &popupStack = context->OpenPopupStack;
    CUE_EDITOR_UI_CHECK(popupStack.Size == 1 && popupStack.back().Window);
    ImGui::ActivateItemByID(ImHashStr("Preferences...", 0, popupStack.back().Window->ID));
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    const auto *preferences = ImGui::FindWindowByName("Preferences###EditorPreferences");
    CUE_EDITOR_UI_CHECK(preferences && preferences->Active && graphicsDraws == 0);
    const auto tabBarId = ImHashStr("PreferencesTabs", 0, preferences->ID);
    const auto generalId = ImHashStr("###PreferencesGeneral", 0, tabBarId);
    for (const auto language : {cue::EditorLanguage::Japanese, cue::EditorLanguage::English})
    {
        ImGui::ActivateItemByID(ImHashStr(cue::editor_text(language, "English", "日本語"), 0, generalId));
        auto changed = empty_frame(*ui, display);
        CUE_EDITOR_UI_CHECK(changed.has_value() && changed.try_value()->size() == 1);
        CUE_EDITOR_UI_CHECK(changed.try_value()->front().kind == cue::EditorActionKind::SetLanguage);
        CUE_EDITOR_UI_CHECK(changed.try_value()->front().language == language);
        display.language = language;
        // 次 Frame から選択言語を使い、環境設定と Dock の Window ID を保持する
        ImGui::NewFrame();
        ImGui::LogToBuffer();
        const auto localized = ui->draw(nullptr, display);
        const auto *expectedLabel = cue::editor_text(language, "No project open", "プロジェクト未選択");
        const bool hasLocalizedLabel = std::string_view(context->LogBuffer.c_str()).find(expectedLabel) !=
                                       std::string_view::npos;
        ImGui::LogFinish();
        ImGui::Render();
        CUE_EDITOR_UI_CHECK(localized.has_value() && hasLocalizedLabel);
        const auto *name = cue::editor_text(language, "Hierarchy###Objects##EditorObjects",
                                           "ヒエラルキー###Objects##EditorObjects");
        const auto *preferencesName = cue::editor_text(language, "Preferences###EditorPreferences",
                                                       "環境設定###EditorPreferences");
        CUE_EDITOR_UI_CHECK(ImGui::FindWindowByName(preferencesName) == preferences && preferences->Active);
        CUE_EDITOR_UI_CHECK(ImGui::FindWindowByName(name) == hierarchy && hierarchy->Active);
        CUE_EDITOR_UI_CHECK(hierarchy->Pos.x == position.x && hierarchy->Pos.y == position.y);
    }
    ImGui::ActivateItemByID(ImHashStr("###PreferencesGraphics", 0, tabBarId));
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value());
    CUE_EDITOR_UI_CHECK(empty_frame(*ui, display).has_value() && graphicsDraws > 0);
    return 0;
}

/// @brief 標準 Dock と Toolbar が有効で、削除確認と独立して操作できることを確認する
int test_asset_browser_ui()
{
    auto scene = cue::Scene::create({1, "91f62c65-ae16-42c8-a1d8-90f47ffc8beb", "Assets"});
    CUE_EDITOR_UI_CHECK(scene.has_value());
    auto application = cue::EditorApplication::create(scene.take_value());
    auto ui = cue::EditorUi::create();
    CUE_EDITOR_UI_CHECK(application.has_value() && ui.has_value());
    const auto &document = (*application.try_value())->document();
    auto &editorUi = **ui.try_value();
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    CUE_EDITOR_UI_CHECK(context != nullptr);
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
    io.DisplaySize = {1280, 720};
    io.DeltaTime = 1.0f / 60.0f;
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));

    auto path = cue::Path::create("C:/Game/Source");
    auto scenePath = cue::Path::create("C:/Game/Source/Preview.cuescene");
    auto imagePath = cue::Path::create("C:/Game/Source/写真.png");
    auto modelPath = cue::Path::create("C:/Game/Source/Room.fbx");
    CUE_EDITOR_UI_CHECK(path.has_value() && scenePath.has_value() && imagePath.has_value() && modelPath.has_value());
    const std::vector<cue::EditorAssetFolder> folders{{path.take_value(), "Source", {},
        {{scenePath.take_value(), "Preview.cuescene", cue::EditorAssetKind::Scene},
         {imagePath.take_value(), "写真.png", cue::EditorAssetKind::File},
         {modelPath.take_value(), "Room.fbx", cue::EditorAssetKind::FbxModelSource}}}};
    cue::EditorUiContext display;
    display.hasAssetBrowser = true;
    display.canManageAssets = true;
    display.assetFolders = folders;
    display.canPlay = true;
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    const auto *left = ImGui::FindWindowByName("Project Folders###EditorProjectFolders");
    const auto *right = ImGui::FindWindowByName("Assets###EditorAssets");
    CUE_EDITOR_UI_CHECK(left && left->Active && right && right->Active);
    CUE_EDITOR_UI_CHECK(left->DockId && right->DockId && left->DockId != right->DockId);
    CUE_EDITOR_UI_CHECK(left->Pos.x < right->Pos.x && left->Pos.y == right->Pos.y);
    const auto *hierarchy = ImGui::FindWindowByName("Hierarchy###Objects##EditorObjects");
    const auto *sceneView = ImGui::FindWindowByName("Scene View##EditorSceneView");
    const auto *inspector = ImGui::FindWindowByName("Inspector##EditorInspector");
    const auto *log = ImGui::FindWindowByName("Log###EditorLog");
    const auto *toolbar = ImGui::FindWindowByName("EditorToolbar");
    CUE_EDITOR_UI_CHECK(hierarchy && sceneView && inspector && log && toolbar && toolbar->Active);
    CUE_EDITOR_UI_CHECK(hierarchy->DockId && sceneView->DockId && inspector->DockId && log->DockId == right->DockId);
    CUE_EDITOR_UI_CHECK(hierarchy->Pos.x < sceneView->Pos.x && sceneView->Pos.x < inspector->Pos.x);
    CUE_EDITOR_UI_CHECK(toolbar->Pos.y + toolbar->Size.y <= hierarchy->Pos.y && sceneView->Pos.y < right->Pos.y);

    ImGui::ActivateItemByID(ImHashStr("ToolbarPlayback", 0, toolbar->ID));
    auto played = frame(editorUi, document, display);
    CUE_EDITOR_UI_CHECK(played.has_value() && played.try_value()->size() == 1 &&
                        played.try_value()->front().kind == cue::EditorActionKind::Play);
    // Play の三角形の内側だけに、不透明な緑の頂点が三つあることを確認する
    const auto playIconColor = ImGui::GetColorU32(ImVec4{0.38f, 0.82f, 0.47f, 1.0f});
    const auto countPlayIconVertices = [toolbar, playIconColor] {
        const auto &vertices = toolbar->DrawList->VtxBuffer;
        return std::count_if(vertices.begin(), vertices.end(), [playIconColor](const ImDrawVert &a_vertex) {
            return a_vertex.col == playIconColor;
        });
    };
    CUE_EDITOR_UI_CHECK(countPlayIconVertices() == 3);
    display.isPlaying = true;
    display.canStop = true;
    ImGui::ActivateItemByID(ImHashStr("ToolbarPlayback", 0, toolbar->ID));
    auto stopped = frame(editorUi, document, display);
    CUE_EDITOR_UI_CHECK(stopped.has_value() && stopped.try_value()->size() == 1 &&
                        stopped.try_value()->front().kind == cue::EditorActionKind::Stop);
    CUE_EDITOR_UI_CHECK(countPlayIconVertices() == 0);
    display.isPlaying = false;

    // 標準幅でツールバーの中央をクリックすると、再生操作の中央側にある Debug Play を実行する
    display.script.canDebugPlay = true;
    io.AddMousePosEvent(toolbar->Pos.x + toolbar->Size.x * 0.5f, toolbar->Pos.y + toolbar->Size.y * 0.5f);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    const auto debugPlay = frame(editorUi, document, display);
    CUE_EDITOR_UI_CHECK(debugPlay.has_value() && debugPlay.try_value()->size() == 1 &&
                        debugPlay.try_value()->front().kind == cue::EditorActionKind::DebugPlay);

    // Scene の行から、背景用の操作ではなく対象 Scene を開く要求を返す
    const auto *grid = ImGui::TableFindByID(ImHashStr("AssetGrid", 0, right->ID));
    CUE_EDITOR_UI_CHECK(!right->Hidden);
    CUE_EDITOR_UI_CHECK(grid);
    io.AddMousePosEvent(grid->Columns[0].WorkMinX + 8,
                        grid->RowPosY1 + grid->RowCellPaddingY + ImGui::GetTextLineHeight() * 0.5f);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    CUE_EDITOR_UI_CHECK(context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(ImHashStr("Open Scene", 0, context->OpenPopupStack.back().Window->ID));
    auto opened = frame(editorUi, document, display);
    CUE_EDITOR_UI_CHECK(opened.has_value() && opened.try_value()->size() == 1 &&
                        opened.try_value()->front().kind == cue::EditorActionKind::OpenAssetScene &&
                        opened.try_value()->front().assetPath.utf8() == "C:/Game/Source/Preview.cuescene");

    // FBX の静的 Import をコンテキストから要求し、Prefab 編集中は同じ項目を無効にする
    CUE_EDITOR_UI_CHECK(grid->ColumnsCount >= 3);
    io.AddMousePosEvent(grid->Columns[2].WorkMinX + 8,
                        grid->RowPosY1 + grid->RowCellPaddingY + ImGui::GetTextLineHeight() * 0.5f);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    display.isEditingPrefab = true;
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    CUE_EDITOR_UI_CHECK(context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    const auto importScene = context->OpenPopupStack.back().Window->GetID("###ImportModelScene");
    ImGui::ActivateItemByID(importScene);
    const auto blocked = frame(editorUi, document, display);
    CUE_EDITOR_UI_CHECK(blocked.has_value() && blocked.try_value()->empty() && context->OpenPopupStack.Size == 1);
    display.isEditingPrefab = false;
    ImGui::ActivateItemByID(importScene);
    const auto sceneImport = frame(editorUi, document, display);
    CUE_EDITOR_UI_CHECK(sceneImport.has_value() && sceneImport.try_value()->size() == 1 &&
                        sceneImport.try_value()->front().kind == cue::EditorActionKind::ImportStaticFbxScene &&
                        sceneImport.try_value()->front().assetPath.utf8() == "C:/Game/Source/Room.fbx");

    // 同じ FBX から Node を保持する取り込みを選べる
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    CUE_EDITOR_UI_CHECK(context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("###ImportFbxNodeHierarchy"));
    const auto nodeImport = frame(editorUi, document, display);
    CUE_EDITOR_UI_CHECK(nodeImport.has_value() && nodeImport.try_value()->size() == 1 &&
                        nodeImport.try_value()->front().kind == cue::EditorActionKind::ImportFbxNodeHierarchy &&
                        nodeImport.try_value()->front().assetPath.utf8() == "C:/Game/Source/Room.fbx");

    // 同じタイルを共通部品に差し替え、Prefab 編集中も実際の右クリックメニューから追加できる
    auto parts = folders;
    auto weapon = cue::Path::create("C:/Game/Source/Weapon.cueprefab");
    CUE_EDITOR_UI_CHECK(weapon.has_value());
    parts.front().assets.back() = {weapon.take_value(), "Weapon.cueprefab", cue::EditorAssetKind::Prefab};
    display.assetFolders = parts;
    display.isEditingPrefab = true;
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    CUE_EDITOR_UI_CHECK(context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("###AddPrefab"));
    const auto placed = frame(editorUi, document, display);
    CUE_EDITOR_UI_CHECK(placed.has_value() && placed.try_value()->size() == 1 &&
                        placed.try_value()->front().kind == cue::EditorActionKind::AddAssetPrefab &&
                        placed.try_value()->front().assetPath.utf8() == "C:/Game/Source/Weapon.cueprefab");
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    CUE_EDITOR_UI_CHECK(context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("###CreateVariant"));
    const auto derived = frame(editorUi, document, display);
    CUE_EDITOR_UI_CHECK(derived.has_value() && derived.try_value()->size() == 1 &&
                        derived.try_value()->front().kind == cue::EditorActionKind::CreatePrefabVariant &&
                        derived.try_value()->front().assetPath.utf8() == "C:/Game/Source/Weapon.cueprefab");
    display.assetFolders = folders;
    display.isEditingPrefab = false;

    // 表示切替と文字入力を実際の Widget へ渡し、検索条件が両モードに適用されることを確認する
    ImGui::ActivateItemByID(ImHashStr("AssetListMode", 0, right->ID));
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    const auto listId = ImHashStr("AssetList", 0, right->ID);
    const auto *list = ImGui::TableFindByID(listId);
    CUE_EDITOR_UI_CHECK(list && list->ColumnsCount == 2 && list->CurrentRow == 3);
    ImGui::ActivateItemByID(ImHashStr("##AssetSearch", 0, right->ID));
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    CUE_EDITOR_UI_CHECK(io.WantTextInput || context->ActiveId == ImHashStr("##AssetSearch", 0, right->ID));
    io.AddInputCharactersUTF8("pREV");
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    CUE_EDITOR_UI_CHECK(ImGui::TableFindByID(listId)->CurrentRow == 1);
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(ImGuiKey_A, true);
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    io.AddKeyEvent(ImGuiKey_A, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    io.AddInputCharactersUTF8("写真");
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    CUE_EDITOR_UI_CHECK(ImGui::TableFindByID(listId)->CurrentRow == 1);
    ImGui::ActivateItemByID(ImHashStr("AssetGridMode", 0, right->ID));
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    grid = ImGui::TableFindByID(ImHashStr("AssetGrid", 0, right->ID));
    CUE_EDITOR_UI_CHECK(grid && grid->LastFrameActive == context->FrameCount && grid->CurrentRow == 0);

    const std::vector<std::string> files{"Source/Move.cpp", "Source/Move.h"};
    const std::vector<std::string> uses{"Scenes/Main.cuescene / Cube"};
    cue::EditorScriptRemovalView removal{"Move", files, uses};
    display.scriptRemoval = &removal;
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    const auto *dialog = ImGui::FindWindowByName("Delete Script?###EditorDeleteScript");
    CUE_EDITOR_UI_CHECK(dialog && dialog->Active);
    ImGui::ActivateItemByID(ImHashStr("Delete from Project", 0, dialog->ID));
    auto accepted = frame(editorUi, document, display);
    CUE_EDITOR_UI_CHECK(accepted.has_value() && accepted.try_value()->size() == 1 &&
                        accepted.try_value()->front().kind == cue::EditorActionKind::ConfirmScriptRemoval);
    display.scriptRemoval = nullptr;
    CUE_EDITOR_UI_CHECK(frame(editorUi, document, display).has_value());
    CUE_EDITOR_UI_CHECK(context->OpenPopupStack.empty());
    return 0;
}

/// @brief Material Inspector の Apply が編集中の値をまとめ、編集権限がない間は保存要求を出さない
int test_material_inspector_ui()
{
    auto scene = cue::Scene::create({1, "53b1ad0d-213e-47d8-b9c5-cc14152c0ea4", "Material Inspector"});
    auto ui = cue::EditorUi::create();
    CUE_EDITOR_UI_CHECK(scene.has_value() && ui.has_value());
    auto application = cue::EditorApplication::create(scene.take_value());
    CUE_EDITOR_UI_CHECK(application.has_value());
    auto &editor = **ui.try_value();
    const auto &document = (*application.try_value())->document();
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    CUE_EDITOR_UI_CHECK(context != nullptr);
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
    io.DisplaySize = {1280, 720};
    io.DeltaTime = 1.0f / 60.0f;
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));

    const auto folder = cue::Path::create("C:/Game/Content");
    const auto path = cue::Path::create("C:/Game/Content/Panel.cuemat");
    const auto originalMapPath = cue::Path::create("C:/Game/Content/Brushed.png");
    const auto replacementMapPath = cue::Path::create("C:/Game/Content/Polished.png");
    const auto colorTexturePath = cue::Path::create("C:/Game/Content/Color.png");
    CUE_EDITOR_UI_CHECK(folder.has_value() && path.has_value() && originalMapPath.has_value() &&
                        replacementMapPath.has_value() && colorTexturePath.has_value());
    const std::vector<cue::EditorAssetFolder> folders{{*folder.try_value(), "Content", {},
        {{*path.try_value(), "Panel.cuemat", cue::EditorAssetKind::Material}}}};
    const std::array<float, 4> color{0.1f, 0.2f, 0.5f, 1.0f};
    const cue::MetallicRoughness imported{0.35f, 0.7f};
    const std::array textures{
        cue::TextureAsset{"12e4aaec-670f-42b6-9d9c-50cb547f19bf", *originalMapPath.try_value(),
                          cue::TextureColorSpace::Linear},
        cue::TextureAsset{"5a5c1cc1-e4bc-4050-be28-e2f74be06187", *replacementMapPath.try_value(),
                          cue::TextureColorSpace::Linear},
        cue::TextureAsset{"aff28995-f3c7-444d-9780-6b85be5633ee", *colorTexturePath.try_value(),
                          cue::TextureColorSpace::Srgb}};
    const std::array references{
        cue::EditorScriptReferenceChoice{cue::ScriptPropertyKind::Asset, textures[0].assetId, "Brushed",
                                         cue::ScriptAssetKind::Texture, textures[0].source},
        cue::EditorScriptReferenceChoice{cue::ScriptPropertyKind::Asset, textures[2].assetId, "Color",
                                         cue::ScriptAssetKind::Texture, textures[2].source},
        cue::EditorScriptReferenceChoice{cue::ScriptPropertyKind::Asset, textures[1].assetId, "Polished",
                                         cue::ScriptAssetKind::Texture, textures[1].source}};
    std::array materials{cue::MaterialAsset{"f32a5251-dd57-4b35-a54e-0eb553de9c26", *path.try_value(),
                                           color, {}, imported, textures[0].assetId}};
    const cue::MaterialAlpha importedAlpha{cue::MaterialAlphaMode::Masked, 0.3f};
    materials[0].alpha = importedAlpha;
    cue::EditorUiContext display;
    display.isProjectOpen = true;
    display.hasAssetBrowser = true;
    display.canManageAssets = true;
    display.assetFolders = folders;
    display.assetContentRoot = *folder.try_value();
    display.materialAssets = materials;
    display.textures = textures;
    display.scriptReferences = references;
    const auto noAction = [&]
    {
        const auto actions = frame(editor, document, display);
        return actions.has_value() && actions.try_value()->empty();
    };
    CUE_EDITOR_UI_CHECK(noAction() && noAction());
    const auto *assets = ImGui::FindWindowByName("Assets###EditorAssets");
    CUE_EDITOR_UI_CHECK(assets);
    const auto *grid = ImGui::TableFindByID(ImHashStr("AssetGrid", 0, assets->ID));
    CUE_EDITOR_UI_CHECK(grid);

    // 選択中の Content 内で作成を要求し、Host に保存先フォルダーだけを渡す
    io.AddMousePosEvent(assets->WorkRect.Max.x - 16.0f, assets->WorkRect.Max.y - 12.0f);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("###CreateMaterial"));
    const auto create = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(create.has_value() && create.try_value()->size() == 1 &&
                        create.try_value()->front().kind == cue::EditorActionKind::CreateMaterial &&
                        create.try_value()->front().assetPath.utf8() == folder.try_value()->utf8());

    io.AddMousePosEvent(grid->Columns[0].WorkMinX + 8,
                        grid->RowPosY1 + grid->RowCellPaddingY + ImGui::GetTextLineHeight() * 0.5f);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("###EditMaterial"));
    CUE_EDITOR_UI_CHECK(noAction() && noAction());
    auto *inspector = ImGui::FindWindowByName("Material Inspector###AssetMaterialColor");
    CUE_EDITOR_UI_CHECK(inspector && inspector->Active);
    const auto toggle = inspector->GetID("###UseMetallicRoughness");
    const auto apply = inspector->GetID("Apply");

    ImGui::ActivateItemByID(toggle);
    CUE_EDITOR_UI_CHECK(noAction());
    display.canManageAssets = false;
    ImGui::ActivateItemByID(apply);
    CUE_EDITOR_UI_CHECK(noAction());
    display.canManageAssets = true;
    // 未適用のプレビューと終了では元のデータや保存用アクションを変更しない
    ImGui::ActivateItemByID(inspector->GetID("Preview in Scene"));
    const auto preview = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(preview.has_value() && preview.try_value()->size() == 1 &&
                        preview.try_value()->front().kind == cue::EditorActionKind::PreviewMaterial &&
                        !preview.try_value()->front().materialMetallicRoughness && materials[0].metallicRoughness == imported);
    display.isPreviewingMaterial = true;
    CUE_EDITOR_UI_CHECK(noAction());
    ImGui::ActivateItemByID(inspector->GetID("End Preview"));
    const auto closed = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(closed.has_value() && closed.try_value()->size() == 1 &&
                        closed.try_value()->front().kind == cue::EditorActionKind::EndMaterialPreview);
    display.isPreviewingMaterial = false;
    ImGui::ActivateItemByID(apply);
    const auto savedLegacy = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(savedLegacy.has_value() && savedLegacy.try_value()->size() == 1);
    const auto &legacy = savedLegacy.try_value()->front();
    CUE_EDITOR_UI_CHECK(legacy.kind == cue::EditorActionKind::SetMaterialProperties &&
                        legacy.assetPath.utf8() == path.try_value()->utf8() &&
                        legacy.materialBaseColor == color && !legacy.materialMetallicRoughness &&
                        !legacy.metallicRoughnessTexture && !legacy.materialAlphaOverride);

    // Host が保存後に Catalog を更新しても、同じ編集中の値へ戻せる
    materials[0].metallicRoughness.reset();
    materials[0].metallicRoughnessTexture.reset();

    // PBR が無効でも Base Color のみを設定・解除でき、Linear の係数 Map は選べない
    const auto baseMap = inspector->GetID("##BaseColorMap");
    ImGui::ActivateItemByID(baseMap);
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    auto *basePopup = context->OpenPopupStack.back().Window;
    ImGui::ActivateItemByID(ImHashStr("Brushed", 0, basePopup->GetID(textures[0].assetId.c_str())));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1);
    ImGui::ActivateItemByID(ImHashStr("Color", 0, basePopup->GetID(textures[2].assetId.c_str())));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.empty());
    ImGui::ActivateItemByID(apply);
    const auto savedBaseMap = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(savedBaseMap.has_value() && savedBaseMap.try_value()->size() == 1 &&
                        savedBaseMap.try_value()->front().kind == cue::EditorActionKind::SetMaterialProperties &&
                        savedBaseMap.try_value()->front().baseColorTexture == textures[2].assetId &&
                        !savedBaseMap.try_value()->front().materialMetallicRoughness);
    materials[0].baseColorTexture = textures[2].assetId;
    ImGui::ActivateItemByID(baseMap);
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("None"));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.empty());
    ImGui::ActivateItemByID(apply);
    const auto clearedBaseMap = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(clearedBaseMap.has_value() && clearedBaseMap.try_value()->size() == 1 &&
                        clearedBaseMap.try_value()->front().kind == cue::EditorActionKind::SetMaterialProperties &&
                        !clearedBaseMap.try_value()->front().baseColorTexture);
    materials[0].baseColorTexture.reset();

    ImGui::ActivateItemByID(toggle);
    CUE_EDITOR_UI_CHECK(noAction());
    ImGui::ActivateItemByID(apply);
    const auto savedPbr = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(savedPbr.has_value() && savedPbr.try_value()->size() == 1);
    const auto &pbr = savedPbr.try_value()->front();
    CUE_EDITOR_UI_CHECK(pbr.kind == cue::EditorActionKind::SetMaterialProperties &&
                        pbr.materialBaseColor == color && pbr.materialMetallicRoughness == imported &&
                        pbr.metallicRoughnessTexture == textures[0].assetId);

    materials[0].metallicRoughness = pbr.materialMetallicRoughness;
    materials[0].metallicRoughnessTexture = pbr.metallicRoughnessTexture;
    const auto mapCombo = inspector->GetID("##MetallicRoughnessMap");
    ImGui::ActivateItemByID(mapCombo);
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    auto *popup = context->OpenPopupStack.back().Window;

    // sRGB は候補に含まれず、Linear の Map 選択も適用まで保存しない
    ImGui::ActivateItemByID(ImHashStr("Color", 0, popup->GetID(textures[2].assetId.c_str())));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1);
    ImGui::ActivateItemByID(ImHashStr("Polished", 0, popup->GetID(textures[1].assetId.c_str())));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.empty());
    ImGui::ActivateItemByID(apply);
    const auto savedMap = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(savedMap.has_value() && savedMap.try_value()->size() == 1);
    const auto &replacement = savedMap.try_value()->front();
    CUE_EDITOR_UI_CHECK(replacement.kind == cue::EditorActionKind::SetMaterialProperties &&
                        replacement.materialBaseColor == color && replacement.materialMetallicRoughness == imported &&
                        replacement.metallicRoughnessTexture == textures[1].assetId);

    materials[0].metallicRoughnessTexture = replacement.metallicRoughnessTexture;
    ImGui::ActivateItemByID(mapCombo);
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("None"));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.empty());
    ImGui::ActivateItemByID(apply);
    const auto clearedMap = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(clearedMap.has_value() && clearedMap.try_value()->size() == 1);
    const auto &cleared = clearedMap.try_value()->front();
    CUE_EDITOR_UI_CHECK(cleared.kind == cue::EditorActionKind::SetMaterialProperties &&
                        cleared.materialBaseColor == color && cleared.materialMetallicRoughness == imported &&
                        !cleared.metallicRoughnessTexture);
    materials[0].metallicRoughnessTexture.reset();

    // Import 済みの MASK を手動で Opaque に変更すると、適用時だけ上書きが保存される
    const auto blendCombo = inspector->GetID("###MaterialAlphaMode");
    ImGui::ActivateItemByID(blendCombo);
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("Opaque"));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.empty());
    ImGui::ActivateItemByID(apply);
    const auto savedAlpha = frame(editor, document, display);
    const cue::MaterialAlpha manualAlpha{cue::MaterialAlphaMode::Opaque, importedAlpha.cutoff};
    CUE_EDITOR_UI_CHECK(savedAlpha.has_value() && savedAlpha.try_value()->size() == 1);
    const auto &alpha = savedAlpha.try_value()->front();
    CUE_EDITOR_UI_CHECK(alpha.kind == cue::EditorActionKind::SetMaterialProperties &&
                        alpha.materialAlphaOverride == manualAlpha);
    materials[0].alphaOverride = alpha.materialAlphaOverride;
    materials[0].alpha.cutoff = 0.65f;

    ImGui::ActivateItemByID(blendCombo);
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("###AlphaFromAsset"));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.empty());
    ImGui::ActivateItemByID(apply);
    const auto restoredAlpha = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(restoredAlpha.has_value() && restoredAlpha.try_value()->size() == 1 &&
                        restoredAlpha.try_value()->front().kind == cue::EditorActionKind::SetMaterialProperties &&
                        !restoredAlpha.try_value()->front().materialAlphaOverride);

    // 既存の色・質感を保ったまま Inspector から法線 Map と発光 Map を同時に設定する
    materials[0].alphaOverride.reset();
    ImGui::ActivateItemByID(inspector->GetID("###SurfaceMaps"));
    CUE_EDITOR_UI_CHECK(noAction() && noAction());
    ImGui::ActivateItemByID(inspector->GetID("##NormalMap"));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    popup = context->OpenPopupStack.back().Window;
    ImGui::ActivateItemByID(ImHashStr("Color", 0, popup->GetID(textures[2].assetId.c_str())));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1);
    ImGui::ActivateItemByID(ImHashStr("Polished", 0, popup->GetID(textures[1].assetId.c_str())));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.empty());
    ImGui::ActivateItemByID(inspector->GetID("##EmissiveMap"));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    popup = context->OpenPopupStack.back().Window;
    ImGui::ActivateItemByID(ImHashStr("Color", 0, popup->GetID(textures[2].assetId.c_str())));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.empty());
    ImGui::ActivateItemByID(apply);
    const auto layered = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(layered.has_value() && layered.try_value()->size() == 1);
    const auto &surface = layered.try_value()->front();
    CUE_EDITOR_UI_CHECK(surface.kind == cue::EditorActionKind::SetMaterialProperties &&
                        surface.materialSurface.normalTexture == textures[1].assetId &&
                        surface.materialSurface.emissiveTexture == textures[2].assetId &&
                        surface.materialMetallicRoughness == imported && surface.materialBaseColor == color);
    materials[0].surface = surface.materialSurface;

    // 未接続の式は保存させず、出力に接続した同じ式をプレビューと適用の両方に渡す
    io.DisplaySize = {1920, 1440};
    ImGui::ActivateItemByID(inspector->GetID("###SurfaceMaps"));
    CUE_EDITOR_UI_CHECK(noAction());
    ImGui::ActivateItemByID(inspector->GetID("###Graph"));
    CUE_EDITOR_UI_CHECK(noAction() && noAction());
    const auto choose = [&](ImGuiID a_combo, const char *a_label)
    {
        ImGui::ActivateItemByID(a_combo);
        if (!noAction() || context->OpenPopupStack.Size != 1 || !context->OpenPopupStack.back().Window)
        {
            return false;
        }
        ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID(a_label));
        return noAction() && context->OpenPopupStack.empty();
    };
    const auto addNode = inspector->GetID("##AddMaterialNode");
    CUE_EDITOR_UI_CHECK(choose(addNode, "Time"));
    ImGui::ActivateItemByID(apply);
    CUE_EDITOR_UI_CHECK(noAction());
    ImGuiWindow *canvas = nullptr;
    const int mainGraph = -1;
    const auto graphId = ImHashStr("##MaterialGraph", 0, ImHashData(&mainGraph, sizeof(mainGraph), inspector->ID));
    for (auto *window : context->Windows)
    {
        if (window->ParentWindow == inspector && window->ChildId == graphId)
        {
            canvas = window;
            break;
        }
    }
    CUE_EDITOR_UI_CHECK(canvas && choose(canvas->GetID("Base RGB"), "1  Time"));
    CUE_EDITOR_UI_CHECK(choose(canvas->GetID("Opacity"), "1  Time"));
    ImGui::ActivateItemByID(inspector->GetID("Preview in Scene"));
    const auto graphPreview = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(graphPreview.has_value() && graphPreview.try_value()->size() == 1 &&
                        graphPreview.try_value()->front().kind == cue::EditorActionKind::PreviewMaterial &&
                        materials[0].surface.graph.nodes.empty());
    ImGui::ActivateItemByID(apply);
    const auto graphSave = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(graphSave.has_value() && graphSave.try_value()->size() == 1);
    const auto &saved = graphSave.try_value()->front();
    const auto &graph = saved.materialSurface.graph;
    CUE_EDITOR_UI_CHECK(saved.kind == cue::EditorActionKind::SetMaterialProperties &&
                        graph == graphPreview.try_value()->front().materialSurface.graph && graph.nodes.size() == 1 &&
                        graph.nodes[0].op == cue::MaterialOperation::Time && graph.outputs[0] == 0 && graph.opacity == 0);
    materials[0].surface = saved.materialSurface;
    const auto reloaded = cue::parse_material_asset(cue::serialize_material_asset(materials[0]), materials[0].source);
    CUE_EDITOR_UI_CHECK(reloaded.has_value() && reloaded.try_value()->surface.graph == graph);
    materials[0] = *reloaded.try_value();
    ImGui::ActivateItemByID(apply);
    CUE_EDITOR_UI_CHECK(noAction());

    // 2 成分の UV を粗さに接続すると適用できない。ノードを削除した場合は参照も取り除く
    CUE_EDITOR_UI_CHECK(choose(addNode, "UV") && choose(canvas->GetID("Roughness"), "2  UV"));
    ImGui::ActivateItemByID(apply);
    CUE_EDITOR_UI_CHECK(noAction());
    const int second = 1;
    ImGui::ActivateItemByID(ImHashStr("X", 0, ImHashData(&second, sizeof(second), canvas->ID)));
    CUE_EDITOR_UI_CHECK(noAction());
    CUE_EDITOR_UI_CHECK(choose(canvas->GetID("Emission RGB"), "1  Time"));
    ImGui::ActivateItemByID(apply);
    const auto rewired = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(rewired.has_value() && rewired.try_value()->size() == 1 &&
                        rewired.try_value()->front().materialSurface.graph.nodes.size() == 1 &&
                        rewired.try_value()->front().materialSurface.graph.outputs[2] == cue::k_noMaterialInput &&
                        rewired.try_value()->front().materialSurface.graph.outputs[3] == 0);

    // 他の Material の関数と既定値を複製し、インスタンス側でだけ上書きを有効にする
    std::array choices{materials[0], materials[0]};
    auto &source = choices[1];
    source.assetId = "fb249ae4-2368-4d77-9b44-9a4511f55543";
    source.source = cue::tests::editor_value(cue::Path::create("C:/Game/Content/Source.cuemat"));
    auto &prototype = source.surface.graph;
    prototype = {};
    auto &function = prototype.functions.emplace_back();
    function.name = "Pulse";
    function.nodes.emplace_back().op = cue::MaterialOperation::FunctionInput;
    auto &sine = function.nodes.emplace_back();
    sine.op = cue::MaterialOperation::Sin;
    sine.inputs[0] = 0;
    function.output = 1;
    auto &parameter = prototype.nodes.emplace_back();
    parameter.op = cue::MaterialOperation::Parameter;
    parameter.name = "Amount";
    parameter.value[0] = 0.5f;
    auto &call = prototype.nodes.emplace_back();
    call.op = cue::MaterialOperation::FunctionCall;
    call.inputs[0] = 0;
    prototype.outputs[3] = 1;
    display.materialAssets = choices;
    ImGui::ActivateItemByID(inspector->GetID("##InstanceSource"));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    const auto sourceId = context->OpenPopupStack.back().Window->GetID(source.assetId.c_str());
    ImGui::ActivateItemByID(ImHashStr(source.source.utf8().c_str(), 0, sourceId));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.empty() && noAction());
    ImGui::ActivateItemByID(ImHashStr("##Override", 0, inspector->GetID("Amount")));
    CUE_EDITOR_UI_CHECK(noAction());
    ImGui::ActivateItemByID(apply);
    const auto copy = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(copy.has_value() && copy.try_value()->size() == 1);
    const auto &instance = copy.try_value()->front().materialSurface.graph;
    CUE_EDITOR_UI_CHECK(copy.try_value()->front().assetPath.utf8() == materials[0].source.utf8() &&
                        prototype.overrides.empty() && instance.functions == prototype.functions &&
                        instance.nodes == prototype.nodes && instance.overrides.size() == 1 &&
                        instance.overrides[0].name == "Amount" && instance.overrides[0].value[0] == 0.5f);

    // 追加した演算をすべてメニューから生成できる。未接続のままでは適用しない
    for (const auto *label : {"SmoothStep", "Power", "Panner", "Rotator", "UV Transform"})
    {
        CUE_EDITOR_UI_CHECK(choose(addNode, label));
    }
    ImGui::ActivateItemByID(apply);
    CUE_EDITOR_UI_CHECK(noAction());
    return 0;
}

/// @brief Effect の作成、Timeline の再生と Seek、永続設定の保存を確認する
int test_effect_editor()
{
    auto scene = cue::Scene::create({1, "2ae56506-bc29-4d08-a403-5ec4771f451c", "Effect Editor"});
    auto ui = cue::EditorUi::create();
    CUE_EDITOR_UI_CHECK(scene.has_value() && ui.has_value());
    auto created = cue::EditorApplication::create(scene.take_value());
    CUE_EDITOR_UI_CHECK(created.has_value());
    auto application = created.take_value();
    auto &editor = **ui.try_value();
    const auto &document = application->document();
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                        &ImGui::DestroyContext);
    CUE_EDITOR_UI_CHECK(context != nullptr);
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
    io.DisplaySize = {1280, 720};
    io.DeltaTime = 1.0f / 60.0f;
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));

    const auto root = cue::Path::create("C:/Game/Content");
    const auto effectPath = cue::Path::create("C:/Game/Content/Sparks.cuefx");
    const auto texturePath = cue::Path::create("C:/Game/Content/Glow.png");
    CUE_EDITOR_UI_CHECK(root.has_value() && effectPath.has_value() && texturePath.has_value());
    constexpr auto k_effectId = "bf94f29c-4e61-4a09-88e0-052f373bf538";
    constexpr auto k_textureId = "c42cf08e-a64f-48ea-b805-204192320c86";
    const std::array folders{cue::EditorAssetFolder{*root.try_value(), "Content", {},
        {{*effectPath.try_value(), "Sparks.cuefx", cue::EditorAssetKind::Effect}}}};
    const std::array textures{cue::TextureAsset{k_textureId, *texturePath.try_value()}};
    const std::array references{cue::EditorScriptReferenceChoice{cue::ScriptPropertyKind::Asset, k_textureId, "Glow",
        cue::ScriptAssetKind::Texture, *texturePath.try_value()}};
    std::array effects{cue::EffectAsset{k_effectId, *effectPath.try_value()}};
    cue::EditorUiContext display;
    display.hasAssetBrowser = true;
    display.canManageAssets = true;
    display.assetFolders = folders;
    display.effects = effects;
    display.textures = textures;
    display.scriptReferences = references;
    display.effectTextureId = 2;
    const auto noAction = [&]
    {
        const auto actions = frame(editor, document, display);
        return actions.has_value() && actions.try_value()->empty();
    };
    CUE_EDITOR_UI_CHECK(noAction() && noAction() && !editor.effect_preview());
    const auto *assets = ImGui::FindWindowByName("Assets###EditorAssets");
    const auto *grid = assets ? ImGui::TableFindByID(ImHashStr("AssetGrid", 0, assets->ID)) : nullptr;
    CUE_EDITOR_UI_CHECK(grid);

    io.AddMousePosEvent(assets->WorkRect.Max.x - 16.0f, assets->WorkRect.Max.y - 12.0f);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("###CreateEffect"));
    const auto create = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(create.has_value() && create.try_value()->size() == 1 &&
                        create.try_value()->front().kind == cue::EditorActionKind::CreateEffect &&
                        create.try_value()->front().assetPath.utf8() == root.try_value()->utf8());

    io.AddMousePosEvent(grid->Columns[0].WorkMinX + 8.0f,
                        grid->RowPosY1 + grid->RowCellPaddingY + ImGui::GetTextLineHeight() * 0.5f);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("###OpenEffectEditor"));
    CUE_EDITOR_UI_CHECK(noAction() && noAction());
    auto *editorWindow = ImGui::FindWindowByName("Effect Editor###EffectEditor");
    CUE_EDITOR_UI_CHECK(editorWindow && editorWindow->Active && editor.effect_preview() &&
                        !editor.effect_preview()->hasParticles);

    auto *timeline = ImGui::FindWindowByName("Timeline###EffectTimeline");
    auto *settingsWindow = ImGui::FindWindowByName("Inspector###EffectSettings");
    auto *previewWindow = ImGui::FindWindowByName("Preview###EffectPreview");
    auto *nodesWindow = ImGui::FindWindowByName("Hierarchy###EffectNodes");
    CUE_EDITOR_UI_CHECK(timeline && settingsWindow && previewWindow && nodesWindow && timeline->DockId &&
                        settingsWindow->DockId && previewWindow->DockId && nodesWindow->DockId);
    const auto workspaceId = timeline->ID;
    ImGui::ActivateItemByID(ImHashStr("###EffectPlay", 0, workspaceId));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->hasParticles);
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->ageSeconds > 0.0f);
    ImGui::ActivateItemByID(ImHashStr("###EffectStop", 0, workspaceId));
    CUE_EDITOR_UI_CHECK(noAction() && !editor.effect_preview()->hasParticles && editor.effect_preview()->ageSeconds == 0);

    const auto firstEmitter = settingsWindow->GetID("0");
    ImGui::ActivateItemByID(ImHashStr("###EffectPlayback", 0, firstEmitter));
    CUE_EDITOR_UI_CHECK(noAction());
    ImGui::ActivateItemByID(ImHashStr("###EffectContinuous", 0, firstEmitter));
    CUE_EDITOR_UI_CHECK(noAction());
    const auto playback = editor.effect_preview()->emitters.front().playback;
    CUE_EDITOR_UI_CHECK(playback.emissionRate == effects.front().emitters.front().count &&
                        playback.emissionDuration == 1.0f && !playback.isLooping);

    // 放出時間の後も寿命が尽きるまでは Preview し、Pause と Seek で時刻を保持する
    io.DeltaTime = 0.25f;
    ImGui::ActivateItemByID(ImHashStr("###EffectPlay", 0, workspaceId));
    CUE_EDITOR_UI_CHECK(noAction());
    for (unsigned index = 0; index < 5; ++index)
    {
        CUE_EDITOR_UI_CHECK(noAction());
    }
    CUE_EDITOR_UI_CHECK(editor.effect_preview()->hasParticles && editor.effect_preview()->ageSeconds == 1.25f);
    ImGui::ActivateItemByID(ImHashStr("###EffectPlay", 0, workspaceId));
    CUE_EDITOR_UI_CHECK(noAction());
    const auto pausedTime = editor.effect_preview()->ageSeconds;
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->ageSeconds == pausedTime);

    const auto seekY = timeline->WorkRect.Min.y + ImGui::GetFrameHeightWithSpacing() +
                       ImGui::GetFrameHeight() * 0.5f;
    io.AddMousePosEvent(timeline->WorkRect.GetCenter().x, seekY);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    CUE_EDITOR_UI_CHECK(noAction());
    const auto seekTime = editor.effect_preview()->ageSeconds;
    CUE_EDITOR_UI_CHECK(seekTime > 0.0f && seekTime < pausedTime && editor.effect_preview()->hasParticles);
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->ageSeconds == seekTime);
    ImGui::ActivateItemByID(ImHashStr("###EffectPlay", 0, workspaceId));
    CUE_EDITOR_UI_CHECK(noAction());
    for (unsigned index = 0; index < 8; ++index)
    {
        CUE_EDITOR_UI_CHECK(noAction());
    }
    CUE_EDITOR_UI_CHECK(!editor.effect_preview()->hasParticles && editor.effect_preview()->ageSeconds == 2.0f);

    ImGui::ActivateItemByID(ImHashStr("###EffectLoop", 0, firstEmitter));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.front().playback.isLooping);
    ImGui::ActivateItemByID(ImHashStr("###EffectRestart", 0, workspaceId));
    CUE_EDITOR_UI_CHECK(noAction());
    for (unsigned index = 0; index < 6; ++index)
    {
        CUE_EDITOR_UI_CHECK(noAction());
    }
    CUE_EDITOR_UI_CHECK(editor.effect_preview()->hasParticles && editor.effect_preview()->ageSeconds == 1.5f);
    ImGui::ActivateItemByID(ImHashStr("###EffectPlayback", 0, firstEmitter));
    CUE_EDITOR_UI_CHECK(noAction());
    ImGui::ActivateItemByID(ImHashStr("###EffectSpawn", 0, firstEmitter));
    CUE_EDITOR_UI_CHECK(noAction());
    ImGui::ActivateItemByID(ImHashStr("##EffectSpriteTexture", 0, firstEmitter));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    auto *popup = context->OpenPopupStack.back().Window;
    ImGui::ActivateItemByID(ImHashStr("Glow", 0, popup->GetID(k_textureId)));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.front().textureAssetId == k_textureId &&
                        !effects.front().emitters.front().textureAssetId);

    // 編集した Blend Mode は Draft だけに反映し、保存用 Action まで引き継ぐ
    ImGui::ActivateItemByID(ImHashStr("##EffectBlendMode", 0, firstEmitter));
    CUE_EDITOR_UI_CHECK(noAction() && context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window);
    ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID("Alpha"));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.front().blendMode == cue::EffectBlendMode::Alpha &&
                        effects.front().emitters.front().blendMode == cue::EffectBlendMode::Additive);

    // Inspector で追加した Graph と Curve の順序を、複製・Undo・保存まで保つ
    ImGui::ActivateItemByID(ImHashStr("###EffectSpriteSettings", 0, firstEmitter));
    CUE_EDITOR_UI_CHECK(noAction());
    const auto addModule = [&](const char *a_name)
    {
        ImGui::ActivateItemByID(ImHashStr("+ Add Module", 0, firstEmitter));
        if (!noAction() || context->OpenPopupStack.Size != 1 || !context->OpenPopupStack.back().Window)
        {
            return false;
        }
        ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID(a_name));
        return noAction();
    };
    CUE_EDITOR_UI_CHECK(addModule("Pulse graph") && addModule("Strength over time"));
    // 先頭モジュールの演算ノードを広い画面で編集し、スタックと同じ式に反映されることを確認する
    const int moduleIndex = 0;
    const auto moduleId = ImHashData(&moduleIndex, sizeof(moduleIndex), firstEmitter);
    const auto detailsId = ImHashStr("##Details", 0, moduleId);
    settingsWindow->StateStorage.SetInt(detailsId, 1);
    CUE_EDITOR_UI_CHECK(noAction());
    const auto graphId = ImHashStr("GraphOpen", 0, detailsId);
    settingsWindow->StateStorage.SetBool(graphId, true);
    CUE_EDITOR_UI_CHECK(noAction() && noAction());
    char graphTitle[64];
    ImFormatString(graphTitle, sizeof(graphTitle), "###Graph%08x", graphId);
    auto *graphWindow = ImGui::FindWindowByName(graphTitle);
    CUE_EDITOR_UI_CHECK(graphWindow && graphWindow->Active);
    const auto before = editor.effect_preview()->emitters.front().modules.front().graph;
    ImGui::ActivateItemByID(graphWindow->GetID("+ Node"));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.front().modules.front().graph.size() ==
                                         before.size() + 1);
    ImGui::ActivateItemByID(graphWindow->GetID("Remove last"));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.front().modules.front().graph == before);
    // フローティング表示のグラフにも Effect の保存と履歴だけを適用する
    ImGui::FocusWindow(graphWindow);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(ImGuiKey_Z, true);
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.front().modules.front().graph.size() ==
                                         before.size() + 1);
    io.AddKeyEvent(ImGuiKey_Z, false);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddKeyEvent(ImGuiKey_Y, true);
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.front().modules.front().graph == before);
    io.AddKeyEvent(ImGuiKey_Y, false);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddKeyEvent(ImGuiKey_S, true);
    const auto savedGraph = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(savedGraph.has_value() && savedGraph.try_value()->size() == 1 &&
                        savedGraph.try_value()->front().kind == cue::EditorActionKind::SaveEffect);
    io.AddKeyEvent(ImGuiKey_S, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    settingsWindow->StateStorage.SetBool(graphId, false);
    settingsWindow->StateStorage.SetInt(detailsId, 0);
    CUE_EDITOR_UI_CHECK(noAction());
    auto original = editor.effect_preview()->emitters.front();
    CUE_EDITOR_UI_CHECK(original.modules.size() == 2 && original.modules.front().source == cue::EffectSource::Graph &&
                        !original.modules.front().graph.empty() && original.modules.back().source == cue::EffectSource::Curve &&
                        !original.modules.back().keys.empty() && cue::is_valid_effect_modules(original.modules));
    original.node.id = 1;
    auto duplicate = original;
    duplicate.node.id = 2;
    ImGui::ActivateItemByID(nodesWindow->GetID("###EffectDuplicateEmitter"));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.size() == 2 &&
                        editor.effect_preview()->emitters.front() == original &&
                        editor.effect_preview()->emitters.back() == duplicate);
    ImGui::ActivateItemByID(nodesWindow->GetID("###EffectDeleteEmitter"));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.size() == 1 &&
                        editor.effect_preview()->emitters.front() == original);
    const auto addNode = [&](const char *a_id)
    {
        ImGui::ActivateItemByID(nodesWindow->GetID("###EffectAdd"));
        if (!noAction() || context->OpenPopupStack.Size != 1 || !context->OpenPopupStack.back().Window)
        {
            return false;
        }
        ImGui::ActivateItemByID(context->OpenPopupStack.back().Window->GetID(a_id));
        return noAction();
    };
    // Group 直下に Beam を追加し、履歴を進退させても親子の ID を保つ
    CUE_EDITOR_UI_CHECK(addNode("###EffectAddGroup") && editor.effect_preview()->emitters.size() == 2);
    CUE_EDITOR_UI_CHECK(addNode("###EffectAddBeam") && editor.effect_preview()->emitters.size() == 3 &&
                        editor.effect_preview()->emitters.back().node.parentId == 2 &&
                        editor.effect_preview()->emitters.back().renderMode == cue::EffectRenderMode::Beam);
    ImGui::ActivateItemByID(editorWindow->GetID("###EffectUndo"));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.size() == 2);
    ImGui::ActivateItemByID(editorWindow->GetID("###EffectRedo"));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.size() == 3 &&
                        editor.effect_preview()->emitters.back().node.parentId == 2);
    // Timeline 側で Group を選択し、枝の複製で子が元の親を参照し続けないことを確認する
    ImGui::ActivateItemByID(ImHashStr("##Track", 0, timeline->GetID("1")));
    CUE_EDITOR_UI_CHECK(noAction());
    ImGui::ActivateItemByID(nodesWindow->GetID("###EffectDuplicateEmitter"));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.size() == 5 &&
                        editor.effect_preview()->emitters[3].node.id == 4 &&
                        editor.effect_preview()->emitters[4].node.parentId == 4);
    ImGui::ActivateItemByID(nodesWindow->GetID("###EffectDeleteEmitter"));
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.size() == 3 &&
                        editor.effect_preview()->emitters.back().node.parentId == 2);
    // 未割り当ての Audio は下書きのままにし、無効な保存要求を送らない
    CUE_EDITOR_UI_CHECK(addNode("Audio") && editor.effect_preview()->emitters.size() == 4 &&
                        !cue::validate_effect_emitters(editor.effect_preview()->emitters).has_value());
    ImGui::ActivateItemByID(editorWindow->GetID("###EffectSave"));
    CUE_EDITOR_UI_CHECK(noAction());
    for (int step = 0; step < 5; ++step)
    {
        ImGui::ActivateItemByID(editorWindow->GetID("###EffectUndo"));
        CUE_EDITOR_UI_CHECK(noAction());
    }
    cue::EffectEmitterDesc fresh;
    fresh.node.id = 2;
    CUE_EDITOR_UI_CHECK(addNode("###EffectAddEmitter") && editor.effect_preview()->emitters.size() == 2 &&
                        editor.effect_preview()->emitters.front() == original &&
                        editor.effect_preview()->emitters.back() == fresh &&
                        editor.effect_preview()->ageSeconds > editor.effect_preview()->emitters.back().lifetime);

    // 発生器が増えても同じ Timeline の先頭へ Seek して再表示できる
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMousePosEvent(timeline->WorkRect.Min.x + ImGui::GetFontSize() * 10.0f + 14.0f, seekY);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(noAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    CUE_EDITOR_UI_CHECK(noAction() && editor.effect_preview()->emitters.size() == 2 &&
                        editor.effect_preview()->ageSeconds < editor.effect_preview()->emitters.back().lifetime &&
                        editor.effect_preview()->hasParticles);

    ImGui::ActivateItemByID(editorWindow->GetID("###EffectSave"));
    const auto save = frame(editor, document, display);
    CUE_EDITOR_UI_CHECK(save.has_value() && save.try_value()->size() == 1);
    const auto &saved = save.try_value()->front();
    CUE_EDITOR_UI_CHECK(saved.kind == cue::EditorActionKind::SaveEffect && saved.effectAsset &&
                        saved.effectAsset->assetId == k_effectId &&
                        saved.effectAsset->emitters == editor.effect_preview()->emitters &&
                        saved.effectAsset->emitters.front() == original);
    // 確認の取消では下書きを保ち、同じ Project の Git 切替では確実に破棄する
    CUE_EDITOR_UI_CHECK(editor.has_unsaved_effect());
    editor.reset();
    auto unsaved = editor.effect_to_save();
    CUE_EDITOR_UI_CHECK(unsaved.has_value() && unsaved.try_value()->emitters == saved.effectAsset->emitters);
    CUE_EDITOR_UI_CHECK(!editor.matches_effect_baseline(*saved.effectAsset));
    editor.accept_saved_effect(unsaved.take_value());
    CUE_EDITOR_UI_CHECK(!editor.has_unsaved_effect() && editor.matches_effect_baseline(*saved.effectAsset));
    editor.reset_project();
    CUE_EDITOR_UI_CHECK(!editor.has_unsaved_effect() && !editor.matches_effect_baseline(*saved.effectAsset));
    return 0;
}

/// @brief 実際の Timeline から Track を追加し、ドラッグと試験再生の履歴を区別する
int test_timeline_editor()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    SceneDescriptor descriptor;
    descriptor.name = "Timeline";
    descriptor.sceneId = "33400000-0000-4000-8000-000000000001";
    const std::string target = "33400000-0000-4000-8000-000000000002";
    const std::string route = "33400000-0000-4000-8000-000000000003";
    auto &parent = descriptor.objects.emplace_back(target, "Target");
    parent.transform->position.x = -2;
    parent.transform->scale.x = 2;
    auto &path = descriptor.objects.emplace_back(route, "Rail");
    path.parentObjectId = target;
    path.spline = default_editor_spline();
    auto config = editor_config(ids);
    auto files = editor_value(create_windows_file_system());
    const auto folder = "TimelineTest-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    config.contentRoot = editor_value(editor_value(files->executable_directory()).join(folder));
    const auto file = editor_value(config.contentRoot->join("Timeline.cuescene"));
    auto app = editor_value(EditorApplication::create(editor_value(Scene::create(descriptor)), std::move(config)));
    CUE_EDITOR_UI_CHECK(app->select_object(target).has_value());
    auto ui = editor_value(EditorUi::create());
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1920, 1080};
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    EditorUiContext display;
    display.displayWidth = io.DisplaySize.x;
    display.displayHeight = io.DisplaySize.y;
    display.sceneTextureId = 0xCE334;
    display.gameTextureId = 0xCE335;
    display.sceneCameraTransform.position.z = 5;
    display.sceneViewDebugCamera = EditorSceneViewCamera{
        editor_value(math::view_from_transform(display.sceneCameraTransform)),
        editor_value(math::perspective_rh_zo(math::degrees_to_radians(60.0f), 16.0f / 9, 0.1f, 1000.0f))};
    const auto tick = [&] { return editor_value(frame(*ui, app->document(), display)); };
    const auto press = [&](ImGuiID a_id)
    {
        ImGui::ActivateItemByID(a_id);
        return tick();
    };
    const auto apply = [&](const std::vector<EditorAction> &a_actions)
    {
        return a_actions.size() == 1 && a_actions.front().kind == EditorActionKind::EditTimeline &&
               app->edit_timeline(a_actions.front().timeline).has_value();
    };
    CUE_EDITOR_UI_CHECK(tick().empty() && tick().empty());
    auto *menu = ImGui::FindWindowByName("##MainMenuBar");
    auto *scene = ImGui::FindWindowByName("Scene View##EditorSceneView");
    auto *game = ImGui::FindWindowByName("Game View##EditorGameView");
    CUE_EDITOR_UI_CHECK(menu && scene && game);
    const auto toggle = [&]()
    {
        const auto &style = ImGui::GetStyle();
        const float x = menu->Pos.x + style.FramePadding.x + style.ItemSpacing.x * 5 + ImGui::CalcTextSize("File").x +
                        ImGui::CalcTextSize("Edit").x + ImGui::CalcTextSize("View").x * 0.5f;
        io.AddMousePosEvent(x, menu->Pos.y + menu->Size.y * 0.5f);
        (void)tick();
        io.AddMouseButtonEvent(0, true);
        (void)tick();
        io.AddMouseButtonEvent(0, false);
        (void)tick();
        return context->OpenPopupStack.Size == 1 && context->OpenPopupStack.back().Window &&
               press(context->OpenPopupStack.back().Window->GetID("Timeline")).empty() && tick().empty();
    };
    CUE_EDITOR_UI_CHECK(toggle());
    auto *window = ImGui::FindWindowByName("Timeline###SceneTimeline");
    CUE_EDITOR_UI_CHECK(window && window->Active);
    ImGui::FocusWindow(window);
    CUE_EDITOR_UI_CHECK(press(window->GetID("###NewDistance")).empty() && tick().empty());
    CUE_EDITOR_UI_CHECK(!context->OpenPopupStack.empty() && context->OpenPopupStack.back().Window);
    const auto menuId = context->OpenPopupStack.back().Window->GetID(route.c_str());
    CUE_EDITOR_UI_CHECK(apply(press(ImHashStr("Rail", 0, menuId))) && tick().empty());
    const auto definition = [&]() -> const SceneTimeline &
    { return app->document().scene().descriptor().timelines.front(); };
    CUE_EDITOR_UI_CHECK(definition().splineId == route && definition().length == 4);
    const auto timelineId = window->GetID(definition().id.c_str());
    CUE_EDITOR_UI_CHECK(apply(press(ImHashStr("###AddTrack", 0, timelineId))) && tick().empty());
    const auto trackId = ImHashStr(definition().tracks[0].id.c_str(), 0, timelineId);
    CUE_EDITOR_UI_CHECK(press(ImHashStr("##TimelineTarget", 0, trackId)).empty() && tick().empty());
    CUE_EDITOR_UI_CHECK(!context->OpenPopupStack.empty() && context->OpenPopupStack.back().Window);
    const auto targetId = context->OpenPopupStack.back().Window->GetID(target.c_str());
    CUE_EDITOR_UI_CHECK(apply(press(ImHashStr("Target", 0, targetId))) && tick().empty());
    CUE_EDITOR_UI_CHECK(definition().tracks[0].targetId == target);

    // 描画された目盛から座標を求め、未選択の経路にだけ再生ヘッドが重なることを確認する
    const auto bounds = [](const ImGuiWindow &a_window, ImU32 a_color)
    {
        ImRect rect{ImVec2{FLT_MAX, FLT_MAX}, ImVec2{-FLT_MAX, -FLT_MAX}};
        for (const auto &vertex : a_window.DrawList->VtxBuffer)
        {
            if (vertex.col == a_color)
            {
                rect.Add(vertex.pos);
            }
        }
        return rect;
    };
    constexpr auto k_cursor = IM_COL32(255, 100, 187, 255);
    const auto cursor = [&] { return bounds(*scene, k_cursor); };
    CUE_EDITOR_UI_CHECK(!cursor().IsInverted() && bounds(*game, k_cursor).IsInverted());
    const auto initial = cursor().GetCenter();
    const auto ruler = bounds(*window, IM_COL32(35, 41, 53, 255));
    CUE_EDITOR_UI_CHECK(!ruler.IsInverted());
    const auto revision = app->document().revision();
    io.AddMousePosEvent(ruler.GetCenter().x, ruler.GetCenter().y);
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddMouseButtonEvent(0, true);
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddMouseButtonEvent(0, false);
    CUE_EDITOR_UI_CHECK(tick().empty() && cursor().GetCenter().x > initial.x && app->document().revision() == revision);
    CUE_EDITOR_UI_CHECK(apply(press(ImHashStr("###AddEvent", 0, trackId))) && tick().empty());
    const auto added = definition();
    const auto point = bounds(*window, IM_COL32(255, 191, 85, 255));
    CUE_EDITOR_UI_CHECK(!point.IsInverted() && added.tracks[0].events[0].start > 0);
    io.AddMousePosEvent(point.GetCenter().x, point.GetCenter().y);
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddMouseButtonEvent(0, true);
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddMousePosEvent(point.GetCenter().x + 80, point.GetCenter().y);
    CUE_EDITOR_UI_CHECK(tick().empty() && definition() == added);
    io.AddMousePosEvent(point.GetCenter().x + 120, point.GetCenter().y);
    io.AddMouseButtonEvent(0, false);
    CUE_EDITOR_UI_CHECK(apply(tick()) && tick().empty());
    const auto moved = definition();
    CUE_EDITOR_UI_CHECK(moved.tracks[0].events[0].start > added.tracks[0].events[0].start &&
                        bounds(*window, IM_COL32(255, 191, 85, 255)).GetCenter().x > point.GetCenter().x + 110);
    CUE_EDITOR_UI_CHECK(app->undo().has_value() && definition() == added && tick().empty());
    CUE_EDITOR_UI_CHECK(app->redo().has_value() && definition() == moved && tick().empty());
    const auto eventId = ImHashStr(moved.tracks[0].events[0].id.c_str(), 0, trackId);
    CUE_EDITOR_UI_CHECK(apply(press(ImHashStr("###DeleteEvent", 0, eventId))) && definition().tracks[0].events.empty());
    CUE_EDITOR_UI_CHECK(app->undo().has_value() && tick().empty());
    CUE_EDITOR_UI_CHECK(apply(press(ImHashStr("###AddTrack", 0, timelineId))) && tick().empty());
    const auto otherId = ImHashStr(definition().tracks[1].id.c_str(), 0, timelineId);
    CUE_EDITOR_UI_CHECK(apply(press(ImHashStr("###MoveUp", 0, otherId))) && tick().empty());
    CUE_EDITOR_UI_CHECK(definition().tracks[1] == moved.tracks[0]);

    // 実ファイルに書いた定義から同じトラックと対象を復元し、保存済み Scene でプレビューを検証する
    const auto authored = definition();
    CUE_EDITOR_UI_CHECK(files->create_directories(file.parent()).has_value());
    CUE_EDITOR_UI_CHECK(app->save_scene(*files, file).has_value() && app->open_scene(*files, file).has_value());
    CUE_EDITOR_UI_CHECK(app->select_object(target).has_value() && tick().empty() && definition() == authored);
    CUE_EDITOR_UI_CHECK(files->remove(file).has_value() && files->remove(file.parent()).has_value());

    // 再生しながら閉じても編集中の姿勢や選択を変えず、再度開いたときは始点で停止する
    const auto text = editor_value(app->document().scene().serialize());
    const auto after = app->document().revision();
    const auto before = cursor().GetCenter();
    io.DeltaTime = 0.125f;
    CUE_EDITOR_UI_CHECK(press(ImHashStr("###TimelinePlay", 0, timelineId)).empty() && tick().empty());
    CUE_EDITOR_UI_CHECK(cursor().GetCenter().x > before.x);
    CUE_EDITOR_UI_CHECK(toggle() && tick().empty() && cursor().IsInverted());
    CUE_EDITOR_UI_CHECK(toggle() && tick().empty() && cursor().GetCenter().x == initial.x);
    CUE_EDITOR_UI_CHECK(!app->document().is_dirty() && !app->document().can_undo() &&
                        app->document().revision() == after && app->document().selected_object_id() == target &&
                        editor_value(app->document().scene().serialize()) == text);
    // 停止中に編集してから逆再生した場合は、経路の末端から始点へ戻る
    CUE_EDITOR_UI_CHECK(apply(press(ImHashStr("###AddTrack", 0, timelineId))) && tick().empty());
    CUE_EDITOR_UI_CHECK(press(ImHashStr("m/s", 0, timelineId)).empty());
    io.AddInputCharactersUTF8("-1");
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddKeyEvent(ImGuiKey_Enter, true);
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddKeyEvent(ImGuiKey_Enter, false);
    CUE_EDITOR_UI_CHECK(tick().empty() && press(ImHashStr("###TimelinePlay", 0, timelineId)).empty());
    const auto end = cursor().GetCenter();
    CUE_EDITOR_UI_CHECK(end.x > initial.x && tick().empty() && cursor().GetCenter().x < end.x);
    CUE_EDITOR_UI_CHECK(apply(press(window->GetID("###NewSeconds"))) && tick().empty());
    CUE_EDITOR_UI_CHECK(cursor().IsInverted() && app->document().scene().descriptor().timelines.size() == 2);
    return 0;
}

/// @brief 実際の Inspector と Scene View を操作し、クリックの占有と操作単位の履歴を確認する
int test_spline_editor()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const auto id = editor_value(app->add_cube());
    auto ui = editor_value(EditorUi::create());
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1920, 1080};
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    EditorUiContext display;
    display.displayWidth = io.DisplaySize.x;
    display.displayHeight = io.DisplaySize.y;
    display.sceneTextureId = 0xCE321;
    display.gameTextureId = 0xCE322;
    display.sceneCameraTransform.position.z = 5;
    const auto view = editor_value(math::view_from_transform(display.sceneCameraTransform));
    const auto projection = editor_value(math::perspective_rh_zo(
        math::degrees_to_radians(60.0f), display.displayWidth / display.displayHeight, 0.1f, 1000.0f));
    display.sceneViewDebugCamera = EditorSceneViewCamera{view, projection};
    display.sceneViewSelection = EditorSceneViewSelection{id};
    // 親側に移動と非均一 Scale がある場合も、入力を経路の Local 座標へ戻す
    const math::floatTransform parent{{-1, 0, 0}, {}, {1.5f, 0.75f, 1.0f}};
    display.sceneViewSelection->parentWorld = editor_value(parent.to_matrix());
    display.sceneViewSelection->world = display.sceneViewSelection->parentWorld;
    const auto tick = [&] { return editor_value(frame(*ui, app->document(), display)); };
    CUE_EDITOR_UI_CHECK(tick().empty() && tick().empty());
    auto *inspector = ImGui::FindWindowByName("Inspector##EditorInspector");
    auto *scene = ImGui::FindWindowByName("Scene View##EditorSceneView");
    auto *game = ImGui::FindWindowByName("Game View##EditorGameView");
    CUE_EDITOR_UI_CHECK(inspector && scene && game);
    ImGui::ActivateItemByID(ImHashStr("###AddComponent", 0, inspector->GetID(id.c_str())));
    CUE_EDITOR_UI_CHECK(tick().empty() && tick().empty() && !context->OpenPopupStack.empty());
    auto *popup = context->OpenPopupStack.back().Window;
    CUE_EDITOR_UI_CHECK(popup);
    ImGui::ActivateItemByID(popup->GetID("Spline"));
    const auto added = tick();
    CUE_EDITOR_UI_CHECK(added.size() == 1 && added.front().kind == EditorActionKind::AddComponent &&
                        added.front().component == EditorComponentKind::Spline && added.front().objectId == id);
    CUE_EDITOR_UI_CHECK(app->add_component(id, added.front().component).has_value() && tick().empty());
    const auto path = [&]() -> const SceneSplineDescriptor & { return *editor_object(*app, id).spline; };
    const auto section = ImHashStr(id.c_str(), 0, inspector->GetID("###InspectorSpline"));
    const auto apply = [&](const std::vector<EditorAction> &a_actions)
    {
        return a_actions.size() == 1 && a_actions.front().kind == EditorActionKind::SetComponentValues &&
               a_actions.front().objectId == id &&
               app->set_component_values(id, a_actions.front().componentValues).has_value();
    };
    const auto press = [&](const char *a_button)
    {
        ImGui::ActivateItemByID(ImHashStr(a_button, 0, section));
        return tick();
    };
    CUE_EDITOR_UI_CHECK(press("###SplineDelete").empty() && path().points.size() == 2);
    CUE_EDITOR_UI_CHECK(press("##SplineSpeed").empty());
    io.AddInputCharactersUTF8("3");
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddKeyEvent(ImGuiKey_Enter, true);
    CUE_EDITOR_UI_CHECK(apply(tick()) && path().points[0].speed == 3.0f);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    CUE_EDITOR_UI_CHECK(tick().empty() && apply(press("###SplineRepeat")) && path().motion.loop && !path().isClosed);
    // 出接線の Y 成分を入力し、直線を曲げてから分割する
    const int axis = 1;
    ImGui::ActivateItemByID(ImHashData(&axis, sizeof(axis), ImHashStr("##SplineOut", 0, section)));
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddInputCharactersUTF8("4");
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddKeyEvent(ImGuiKey_Enter, true);
    CUE_EDITOR_UI_CHECK(apply(tick()) && path().points[0].outTangent.y == 4.0f);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    CUE_EDITOR_UI_CHECK(tick().empty());
    SplineComponent original;
    CUE_EDITOR_UI_CHECK(original.set_points(path().points).has_value());
    CUE_EDITOR_UI_CHECK(apply(press("###SplineInsert")) && path().points.size() == 3);
    CUE_EDITOR_UI_CHECK(path().points[1].speed == 3.0f);
    SplineComponent split;
    CUE_EDITOR_UI_CHECK(split.set_points(path().points).has_value());
    for (int i = 0; i < 16; ++i)
    {
        auto before = editor_value(original.evaluate(0, i / 16.0f));
        auto after = editor_value(split.evaluate(i / 8, (i % 8) / 8.0f));
        CUE_EDITOR_UI_CHECK(math::length(before.position - after.position) < 0.00001f);
    }
    const auto curve = path();
    CUE_EDITOR_UI_CHECK(apply(press("###SplineAdd")) && path().points.size() == 4);
    CUE_EDITOR_UI_CHECK(apply(press("###SplineDelete")) && path() == curve);
    CUE_EDITOR_UI_CHECK(apply(press("###SplineLoop")) && path().isClosed && tick().empty());

    const auto bounds = [](const ImGuiWindow &a_window, ImU32 a_color)
    {
        ImRect rect{ImVec2{FLT_MAX, FLT_MAX}, ImVec2{-FLT_MAX, -FLT_MAX}};
        for (const auto &vertex : a_window.DrawList->VtxBuffer)
        {
            if ((vertex.col & 0xffffffu) == a_color && (vertex.col >> 24) != 0)
            {
                rect.Add(vertex.pos);
            }
        }
        return rect;
    };
    constexpr auto k_pathColor = IM_COL32(66, 217, 246, 0);
    CUE_EDITOR_UI_CHECK(!bounds(*scene, k_pathColor).IsInverted() && bounds(*game, k_pathColor).IsInverted());

    // Scene View の再生リングが動き、一時停止中は同じ位置に留まる。プレビューだけでは履歴を増やさない
    constexpr auto k_cursor = IM_COL32(102, 255, 156, 0);
    const auto cursor = [&] { return bounds(*scene, k_cursor).GetCenter(); };
    CUE_EDITOR_UI_CHECK(!bounds(*scene, k_cursor).IsInverted() && bounds(*game, k_cursor).IsInverted());
    const auto origin = cursor();
    const auto revision = app->document().revision();
    io.DeltaTime = 0.125f;
    CUE_EDITOR_UI_CHECK(press("###SplinePlay").empty() && tick().empty());
    CUE_EDITOR_UI_CHECK(std::abs(cursor().x - origin.x) > 1);
    CUE_EDITOR_UI_CHECK(press("###SplinePlay").empty());
    const auto paused = cursor();
    CUE_EDITOR_UI_CHECK(tick().empty() && cursor().x == paused.x && cursor().y == paused.y);
    CUE_EDITOR_UI_CHECK(press("###SplinePlay").empty() && tick().empty() && cursor().x != paused.x);
    CUE_EDITOR_UI_CHECK(press("###SplineStop").empty() && tick().empty() && cursor().x == origin.x);
    CUE_EDITOR_UI_CHECK(app->document().revision() == revision);
    io.DeltaTime = 1.0f / 60;
    CUE_EDITOR_UI_CHECK(apply(press("###SplineAddMarker")) && path().motion.markers.size() == 1 && tick().empty());
    const auto markerId = ImHashStr("0", 0, section);
    ImGui::ActivateItemByID(ImHashStr("##MarkerName", 0, markerId));
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(ImGuiKey_A, true);
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddKeyEvent(ImGuiKey_A, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddInputCharactersUTF8("Gate");
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddKeyEvent(ImGuiKey_Enter, true);
    CUE_EDITOR_UI_CHECK(apply(tick()) && path().motion.markers.front().name == "Gate");
    io.AddKeyEvent(ImGuiKey_Enter, false);
    CUE_EDITOR_UI_CHECK(tick().empty());
    ImGui::ActivateItemByID(ImHashStr("##MarkerDistance", 0, markerId));
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddInputCharactersUTF8("0.75");
    CUE_EDITOR_UI_CHECK(tick().empty());
    io.AddKeyEvent(ImGuiKey_Enter, true);
    CUE_EDITOR_UI_CHECK(apply(tick()) && path().motion.markers.front().distance == 0.75f);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    CUE_EDITOR_UI_CHECK(tick().empty());
    ImGui::ActivateItemByID(ImHashStr("###RemoveMarker", 0, markerId));
    CUE_EDITOR_UI_CHECK(apply(tick()) && path().motion.markers.empty());
    CUE_EDITOR_UI_CHECK(app->undo().has_value() && path().motion.markers.size() == 1 && tick().empty());

    // 軸をドラッグする各 Frame で背後の Cube の選択や Transform 変更が発行されないことも検査する
    const auto image = texture_bounds(*scene, display.sceneTextureId);
    const auto drag = [&](math::float3 a_local, bool a_cancel)
    {
        const auto p =
            math::float4{a_local.x, a_local.y, a_local.z, 1} * display.sceneViewSelection->world * view * projection;
        io.AddMousePosEvent(image.GetCenter().x + image.GetWidth() * 0.5f * p.x / p.w,
                            image.GetCenter().y - image.GetHeight() * 0.5f * p.y / p.w);
        CUE_EDITOR_UI_CHECK(tick().empty());
        io.AddMouseButtonEvent(0, true);
        CUE_EDITOR_UI_CHECK(tick().empty());
        io.AddMouseButtonEvent(0, false);
        CUE_EDITOR_UI_CHECK(tick().empty());
        io.AddMousePosEvent(image.Min.x + 12, image.Max.y - 12);
        CUE_EDITOR_UI_CHECK(tick().empty() && tick().empty());
        const auto red = bounds(*scene, IM_COL32(170, 0, 0, 0));
        CUE_EDITOR_UI_CHECK(red.GetWidth() > 8);
        const auto axisPoint = red.GetCenter();
        io.AddMousePosEvent(axisPoint.x, axisPoint.y);
        CUE_EDITOR_UI_CHECK(tick().empty());
        io.AddMouseButtonEvent(0, true);
        CUE_EDITOR_UI_CHECK(tick().empty());
        io.AddMousePosEvent(axisPoint.x + 18, axisPoint.y);
        CUE_EDITOR_UI_CHECK(tick().empty());
        io.AddMousePosEvent(axisPoint.x + 24, axisPoint.y);
        CUE_EDITOR_UI_CHECK(tick().empty());
        if (a_cancel)
        {
            io.AddKeyEvent(ImGuiKey_Escape, true);
            CUE_EDITOR_UI_CHECK(tick().empty());
            io.AddKeyEvent(ImGuiKey_Escape, false);
        }
        io.AddMouseButtonEvent(0, false);
        const auto actions = tick();
        CUE_EDITOR_UI_CHECK(a_cancel ? actions.empty() : apply(actions));
        CUE_EDITOR_UI_CHECK(tick().empty());
        return 0;
    };
    const auto before = path();
    CUE_EDITOR_UI_CHECK(drag({}, false) == 0);
    const auto moved = path();
    CUE_EDITOR_UI_CHECK(moved.points[0].position.x > 0 && moved.points[1] == before.points[1]);
    const auto pixelDelta = moved.points[0].position.x * parent.scale.x * projection.values[0][0] * image.GetWidth() *
                            0.5f / display.sceneCameraTransform.position.z;
    CUE_EDITOR_UI_CHECK(std::abs(pixelDelta - 24.0f) < 1.0f);
    CUE_EDITOR_UI_CHECK(app->undo().has_value() && path() == before);
    CUE_EDITOR_UI_CHECK(app->redo().has_value() && path() == moved && tick().empty());
    const auto &first = moved.points.front();
    const auto outgoing = first.position + first.outTangent * (1.0f / 3);
    CUE_EDITOR_UI_CHECK(drag(outgoing, true) == 0 && path() == moved);
    CUE_EDITOR_UI_CHECK(drag(outgoing, false) == 0);
    CUE_EDITOR_UI_CHECK(path().points.front().position == first.position &&
                        path().points.front().outTangent.x > first.outTangent.x);
    CUE_EDITOR_UI_CHECK(app->document().selected_object_id() == id &&
                        editor_object(*app, id).transform->position == math::float3{});

    EditorMemoryFiles files;
    const auto file = editor_value(Path::create("/Content/Scenes/Curve.cuescene"));
    const auto saved = path();
    CUE_EDITOR_UI_CHECK(app->save_scene(files, file).has_value() && app->open_scene(files, file).has_value());
    CUE_EDITOR_UI_CHECK(path() == saved && !app->document().is_dirty());
    CUE_EDITOR_UI_CHECK(app->select_object(id).has_value() && tick().empty());
    // 閉路の末尾から先頭への Bézier 区間でも、分割で先頭点を複製せずに形状を保つ
    CUE_EDITOR_UI_CHECK(apply(press("###SplineAdd")));
    auto loop = path();
    loop.points.back().interpolation = math::SplineInterpolation::Bezier;
    loop.points.back().outTangent = {0, -1, 0};
    loop.points.front().inTangent = {0, 1, 0};
    CUE_EDITOR_UI_CHECK(app->set_component_values(id, loop).has_value() && tick().empty());
    CUE_EDITOR_UI_CHECK(apply(press("###SplineInsert")) && path().points.size() == loop.points.size() + 1);
    CUE_EDITOR_UI_CHECK(original.set_points(loop.points, true).has_value());
    CUE_EDITOR_UI_CHECK(split.set_points(path().points, true).has_value());
    const auto last = loop.points.size() - 1;
    for (int i = 0; i <= 16; ++i)
    {
        const auto a = editor_value(original.evaluate(last, i / 16.0f));
        const auto b = editor_value(split.evaluate(last + (i >= 8), i >= 8 ? (i - 8) / 8.0f : i / 8.0f));
        CUE_EDITOR_UI_CHECK(math::length(a.position - b.position) < 0.00001f);
    }
    CUE_EDITOR_UI_CHECK(app->undo().has_value() && path() == loop);
    display.isPlayBusy = true;
    CUE_EDITOR_UI_CHECK(press("###SplineAdd").empty() && bounds(*scene, k_pathColor).IsInverted());
    return 0;
}

/// @brief Scene View の表示切替と ImGuizmo の Drag を、実入力と一回の Undo で確認する
int test_scene_gizmos()
{
    unsigned ids = 0;
    auto created = cue::EditorApplication::create(std::nullopt, cue::tests::editor_config(ids));
    CUE_EDITOR_UI_CHECK(created.has_value());
    auto app = created.take_value();
    auto added = app->add_cube();
    CUE_EDITOR_UI_CHECK(added.has_value());
    const auto objectId = added.take_value();
    auto uiResult = cue::EditorUi::create();
    CUE_EDITOR_UI_CHECK(uiResult.has_value());
    auto ui = uiResult.take_value();
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1280, 720};
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));

    cue::EditorUiContext display;
    display.sceneTextureId = 0xCE031;
    display.gameTextureId = 0xCE032;
    auto content = cue::Path::create("/Content");
    CUE_EDITOR_UI_CHECK(content.has_value());
    const cue::EditorAssetFolder folders[] = {{content.take_value(), "Content"}};
    display.hasAssetBrowser = true;
    display.assetFolders = folders;
    const auto view = cue::math::view_from_transform(display.sceneCameraTransform);
    const auto projection = cue::math::perspective_rh_zo(cue::math::degrees_to_radians(60.0f),
                                                          display.displayWidth / display.displayHeight, 0.1f, 1000.0f);
    CUE_EDITOR_UI_CHECK(view.has_value() && projection.has_value());
    display.sceneViewDebugCamera = cue::EditorSceneViewCamera{*view.try_value(), *projection.try_value()};
    display.sceneViewSelection = cue::EditorSceneViewSelection{objectId};
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    auto *sceneView = ImGui::FindWindowByName("Scene View##EditorSceneView");
    CUE_EDITOR_UI_CHECK(sceneView != nullptr);
    // 実際の Combo から診断表示を選ぶ。描画方式の変更で使えなくなった表示は通常へ戻す
    const auto selectDisplay = [&](const char *a_name, cue::SceneDisplay a_display)
    {
        ImGui::ActivateItemByID(sceneView->GetID("##SceneDisplay"));
        if (!frame(*ui, app->document(), display).has_value() || context->OpenPopupStack.empty() ||
            !context->OpenPopupStack.back().Window)
        {
            return false;
        }
        auto *popup = context->OpenPopupStack.back().Window;
        ImGui::SetScrollY(popup, popup->ContentSize.y);
        if (!frame(*ui, app->document(), display).has_value())
        {
            return false;
        }
        ImGui::ActivateItemByID(popup->GetID(a_name));
        return frame(*ui, app->document(), display).has_value() && context->OpenPopupStack.empty() &&
               ui->view_visibility().sceneDisplay == a_display;
    };
    display.hasSceneGBuffer = true;
    CUE_EDITOR_UI_CHECK(selectDisplay("GBuffer", cue::SceneDisplay::GBuffer));
    display.hasSceneGBuffer = false;
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value() &&
                        ui->view_visibility().sceneDisplay == cue::SceneDisplay::Lit);
    display.usesSceneMeshShader = true;
    CUE_EDITOR_UI_CHECK(selectDisplay("Meshlet ID", cue::SceneDisplay::MeshletId));
    display.usesSceneMeshShader = false;
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value() &&
                        ui->view_visibility().sceneDisplay == cue::SceneDisplay::Lit);
    ImGuiWindow *toolbar = nullptr;
    const auto toolbarId = sceneView->GetID("SceneViewTools");
    for (auto *window : context->Windows)
    {
        if (window->ParentWindow == sceneView && window->ChildId == toolbarId)
        {
            toolbar = window;
            break;
        }
    }
    CUE_EDITOR_UI_CHECK(toolbar != nullptr);

    // 実際に描かれた X 軸の線をクリックするため、固定された画面サイズや位置を前提にしない
    ImRect axisBounds{ImVec2{FLT_MAX, FLT_MAX}, ImVec2{-FLT_MAX, -FLT_MAX}};
    for (const auto &vertex : sceneView->DrawList->VtxBuffer)
    {
        if ((vertex.col & 0xffffffu) == IM_COL32(170, 0, 0, 0) && (vertex.col >> 24) != 0)
        {
            axisBounds.Add(vertex.pos);
        }
    }
    CUE_EDITOR_UI_CHECK(axisBounds.GetWidth() > 8.0f && axisBounds.GetHeight() > 0.0f);
    const auto point = axisBounds.GetCenter();
    io.AddMousePosEvent(point.x, point.y);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());

    unsigned begins = 0;
    unsigned commits = 0;
    const auto applyDrag = [&]
    {
        auto actions = frame(*ui, app->document(), display);
        CUE_EDITOR_UI_CHECK(actions.has_value());
        for (const auto &action : *actions.try_value())
        {
            CUE_EDITOR_UI_CHECK(action.objectId == objectId);
            switch (action.kind)
            {
            case cue::EditorActionKind::BeginTransformEdit:
                CUE_EDITOR_UI_CHECK(app->begin_transform_edit(objectId).has_value());
                ++begins;
                break;
            case cue::EditorActionKind::PreviewTransform:
            {
                CUE_EDITOR_UI_CHECK(app->preview_transform(action.transform).has_value());
                display.sceneViewSelection->local = action.transform;
                const auto world = action.transform.to_matrix();
                CUE_EDITOR_UI_CHECK(world.has_value());
                display.sceneViewSelection->world = *world.try_value();
                break;
            }
            case cue::EditorActionKind::CommitTransformEdit:
                CUE_EDITOR_UI_CHECK(app->commit_transform_edit().has_value());
                ++commits;
                break;
            default:
                return __LINE__;
            }
        }
        return 0;
    };
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddMousePosEvent(point.x + 24.0f, point.y);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    CUE_EDITOR_UI_CHECK(begins == 1 && commits == 1 && !app->document().is_transform_editing());
    const auto position = app->document().scene().descriptor().objects.back().transform->position;
    CUE_EDITOR_UI_CHECK(position.x > 0.0f && cue::math::nearly_equal(position.y, 0.0f));
    CUE_EDITOR_UI_CHECK(app->undo().has_value() &&
                        app->document().scene().descriptor().objects.back().transform->position == cue::math::float3{});
    display.sceneViewSelection = cue::EditorSceneViewSelection{objectId};

    // 操作間隔を有効にした場合も、一回の Drag を一回の Undo で戻せる
    ImGui::ActivateItemByID(toolbar->GetID("###GizmoSnap"));
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    io.AddMousePosEvent(point.x, point.y);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddMousePosEvent(point.x + 48.0f, point.y);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    const float snapped = app->document().scene().descriptor().objects.back().transform->position.x;
    CUE_EDITOR_UI_CHECK(snapped > 0 && cue::math::nearly_equal(snapped / 0.25f, std::round(snapped / 0.25f)));
    CUE_EDITOR_UI_CHECK(begins == 2 && commits == 2 && app->undo().has_value());
    display.sceneViewSelection = cue::EditorSceneViewSelection{objectId};

    // 1 倍が刻みの倍数にならない値を実際のツールバーへ入力する
    ImGui::ActivateItemByID(toolbar->GetID("###GizmoScale"));
    CUE_EDITOR_UI_CHECK(applyDrag() == 0 && applyDrag() == 0);
    io.AddMousePosEvent(toolbar->DC.CursorMaxPos.x - 12.0f,
                        toolbar->DC.CursorMaxPos.y - ImGui::GetFrameHeight() * 0.5f);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0 && io.WantTextInput);
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddKeyEvent(ImGuiKey_A, true);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddKeyEvent(ImGuiKey_A, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddInputCharactersUTF8("0.4");
    CUE_EDITOR_UI_CHECK(applyDrag() == 0 && std::strcmp(context->InputTextState.GetText(), "0.4") == 0);
    io.AddKeyEvent(ImGuiKey_Enter, true);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);

    // 単軸の Drag は他軸を厳密に保持し、中心の Drag は全軸に同じ倍率を適用する
    const auto center = texture_bounds(*sceneView, display.sceneTextureId).GetCenter();
    const float handle = (axisBounds.Max.x - center.x) * 0.77f;
    const auto scale = [&] { return app->document().scene().descriptor().objects.back().transform->scale; };
    /// @brief 押下時の不変性、確定値、Undo / Redo の単位を同じ Drag で確認する
    const auto dragScale = [&](ImVec2 a_start, ImVec2 a_delta, cue::math::float3 a_expected)
    {
        const auto before = scale();
        const auto serial = commits;
        io.AddMousePosEvent(a_start.x, a_start.y);
        CUE_EDITOR_UI_CHECK(applyDrag() == 0);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        CUE_EDITOR_UI_CHECK(applyDrag() == 0 && begins == serial + 1 && scale() == before);
        io.AddMousePosEvent(a_start.x + a_delta.x, a_start.y + a_delta.y);
        CUE_EDITOR_UI_CHECK(applyDrag() == 0);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        CUE_EDITOR_UI_CHECK(applyDrag() == 0 && commits == serial + 1);
        const auto after = scale();
        CUE_EDITOR_UI_CHECK(after == a_expected);
        CUE_EDITOR_UI_CHECK(app->undo().has_value() && scale() == before);
        CUE_EDITOR_UI_CHECK(app->redo().has_value() && scale() == after);
        CUE_EDITOR_UI_CHECK(app->undo().has_value());
        display.sceneViewSelection->local.scale = before;
        display.sceneViewSelection->world = cue::tests::editor_value(display.sceneViewSelection->local.to_matrix());
        return 0;
    };
    const ImVec2 horizontal{center.x + handle, center.y};
    CUE_EDITOR_UI_CHECK(dragScale(horizontal, {27, 0}, {2.4f, 1, 1}) == 0);
    // Y 軸はツールバーを避けて内側を掴み、中心へ向けて縮小する
    CUE_EDITOR_UI_CHECK(dragScale({center.x, center.y - handle * 0.8f}, {0, 6}, {1, 0.4f, 1}) == 0);
    CUE_EDITOR_UI_CHECK(dragScale(center, {27, 0}, {1.2f, 1.2f, 1.2f}) == 0);

    // Local Z 軸を画面の右に向け、元の符号と非均等な Scale が保持されることも確認する
    auto &selection = *display.sceneViewSelection;
    selection.local.rotation = cue::tests::editor_value(
        cue::math::rotation_axis_angle(cue::math::float3{0, 1, 0}, cue::math::degrees_to_radians(90.0f)));
    selection.worldRotation = selection.local.rotation;
    selection.local.scale = {-1.75f, 0.65f, -2.0f};
    selection.world = cue::tests::editor_value(selection.local.to_matrix());
    CUE_EDITOR_UI_CHECK(app->set_transform(objectId, selection.local).has_value());
    CUE_EDITOR_UI_CHECK(dragScale(horizontal, {27, 0}, {-1.75f, 0.65f, -4.8f}) == 0);
    CUE_EDITOR_UI_CHECK(app->undo().has_value());
    display.sceneViewSelection = cue::EditorSceneViewSelection{objectId};
    ImGui::ActivateItemByID(toolbar->GetID("###GizmoMove"));
    CUE_EDITOR_UI_CHECK(applyDrag() == 0);
    ImGui::ActivateItemByID(toolbar->GetID("###GizmoSnap"));
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());

    // 軸の外で押し、Drag 閾値内でハンドルに近づいても、押し始めた位置の選択を返す
    io.AddMousePosEvent(point.x, point.y + 14.0f);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    const auto pressNearAxis = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(pressNearAxis.has_value() && pressNearAxis.try_value()->empty());
    io.AddMousePosEvent(point.x, point.y + 10.0f);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    const auto releaseOverAxis = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(releaseOverAxis.has_value() && releaseOverAxis.try_value()->size() == 1 &&
                        releaseOverAxis.try_value()->front().kind == cue::EditorActionKind::PickSceneObject);

    ImGui::ActivateItemByID(toolbar->GetID("###SceneWireframe"));
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value() && ui->view_visibility().isSceneWireframe);
    ImGui::ActivateItemByID(toolbar->GetID("###SceneGizmos"));
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value() && !ui->view_visibility().showSceneGizmos);

    // 画像の Clip / Aspect で決まった実際の四角形を使用し、Toolbar にはクリックしない
    const auto imageBounds = [&] { return texture_bounds(*sceneView, static_cast<ImTextureID>(display.sceneTextureId)); };
    const auto meshImage = imageBounds();
    CUE_EDITOR_UI_CHECK(meshImage.GetWidth() > 60.0f && meshImage.GetHeight() > 60.0f);
    const ImVec2 meshPoint{meshImage.Min.x + meshImage.GetWidth() * 0.25f,
                           meshImage.Min.y + meshImage.GetHeight() * 0.25f};
    io.AddMousePosEvent(meshPoint.x, meshPoint.y);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());

    // Scene View より後に描く検索欄へ入力フォーカスがあっても最初のクリックが届く
    auto *assetWindow = ImGui::FindWindowByName("Assets###EditorAssets");
    CUE_EDITOR_UI_CHECK(assetWindow != nullptr);
    const auto searchId = assetWindow->GetID("##AssetSearch");
    ImGui::ActivateItemByID(searchId);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value() && ImGui::GetActiveID() == searchId);
    io.AddInputCharactersUTF8("still here");
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value() && ImGui::GetActiveID() == searchId);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    const auto pressed = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(pressed.has_value() && pressed.try_value()->empty() && ImGui::GetActiveID() != searchId);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    const auto picked = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(picked.has_value() && picked.try_value()->size() == 1);
    const auto &pick = picked.try_value()->front();
    CUE_EDITOR_UI_CHECK(pick.kind == cue::EditorActionKind::PickSceneObject && pick.objectId.empty() &&
                        cue::math::nearly_equal(pick.scenePickNdc.x, -0.5f, 0.02f) &&
                        cue::math::nearly_equal(pick.scenePickNdc.y, 0.5f, 0.02f));

    // 閾値を超えてから押下位置へ戻っても選択しない
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    io.AddMousePosEvent(meshPoint.x + 30.0f, meshPoint.y);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    io.AddMousePosEvent(meshPoint.x, meshPoint.y);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    const auto dragged = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(dragged.has_value() && dragged.try_value()->empty());

    const auto &camera = app->document().scene().descriptor().objects.front();
    cue::EditorSceneViewCameraMarker markers[] = {{{}, camera.objectId, std::nullopt}};
    display.sceneViewCameraMarkers = markers;
    display.sceneViewSelection.reset();
    ImGui::ActivateItemByID(toolbar->GetID("###SceneGizmos"));
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value() && ui->view_visibility().showSceneGizmos);
    const auto iconPoint = imageBounds().GetCenter();
    // 視錐台がなくても、中心から少し外れたアイコンの位置をクリックして選択できる
    io.AddMousePosEvent(iconPoint.x + 8.0f, iconPoint.y);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    const auto cameraPicked = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(cameraPicked.has_value() && cameraPicked.try_value()->size() == 1 &&
                        cameraPicked.try_value()->front().kind == cue::EditorActionKind::PickSceneObject &&
                        cameraPicked.try_value()->front().objectId == camera.objectId);
    // 視錐台の線は選べるが、線から離れた内部はメッシュの選択に使える
    markers[0].frustumCorners = std::array<cue::math::float3, 8>{
        cue::math::float3{-0.9f, -0.45f, 0}, {0.9f, -0.45f, 0}, {0.9f, 0.45f, 0}, {-0.9f, 0.45f, 0},
        {-1.6f, -0.8f, -2}, {1.6f, -0.8f, -2}, {1.6f, 0.8f, -2}, {-1.6f, 0.8f, -2}};
    const auto cameraImage = imageBounds();
    const auto clipEdge = cue::math::float4{0.0f, -0.45f, 0.0f, 1.0f} * *view.try_value() * *projection.try_value();
    const float edgeY = cameraImage.Min.y + (0.5f - clipEdge.y / (2.0f * clipEdge.w)) * cameraImage.GetHeight();
    io.AddMousePosEvent(iconPoint.x, edgeY);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    const float edgePressY = io.MousePos.y;
    // Camera の Hit からだけ外れる程度のずれでも、Camera 候補と座標は押下時の値を使う
    io.AddMousePosEvent(iconPoint.x, edgeY + 5.0f);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    const auto edgePicked = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(edgePicked.has_value() && edgePicked.try_value()->size() == 1 &&
                        edgePicked.try_value()->front().kind == cue::EditorActionKind::PickSceneObject &&
                        edgePicked.try_value()->front().objectId == camera.objectId &&
                        cue::math::nearly_equal(edgePicked.try_value()->front().scenePickNdc.y,
                                                1.0f - 2.0f * (edgePressY - cameraImage.Min.y) / cameraImage.GetHeight()));
    io.AddMousePosEvent(iconPoint.x, iconPoint.y + cameraImage.GetHeight() * 0.09f);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    const auto insideFrustum = frame(*ui, app->document(), display);
    CUE_EDITOR_UI_CHECK(insideFrustum.has_value() && insideFrustum.try_value()->size() == 1 &&
                        insideFrustum.try_value()->front().kind == cue::EditorActionKind::PickSceneObject &&
                        insideFrustum.try_value()->front().objectId.empty());

    // Camera を 180 度ロールすると上方向マーカーも反対側へ移り、三角形の内側から選べる
    const auto pickUpMarker = [&](float a_worldY)
    {
        const auto clip = cue::math::float4{0.0f, a_worldY, -2.0f, 1.0f} * *view.try_value() * *projection.try_value();
        const float y = cameraImage.Min.y + (0.5f - clip.y / (2.0f * clip.w)) * cameraImage.GetHeight();
        io.AddMousePosEvent(iconPoint.x, y);
        if (!frame(*ui, app->document(), display).has_value())
        {
            return false;
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        const auto pressed = frame(*ui, app->document(), display);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        const auto released = frame(*ui, app->document(), display);
        return pressed.has_value() && pressed.try_value()->empty() && released.has_value() &&
               released.try_value()->size() == 1 &&
               released.try_value()->front().kind == cue::EditorActionKind::PickSceneObject &&
               released.try_value()->front().objectId == camera.objectId;
    };
    CUE_EDITOR_UI_CHECK(pickUpMarker(1.0f));
    for (auto &corner : *markers[0].frustumCorners)
    {
        corner.x = -corner.x;
        corner.y = -corner.y;
    }
    CUE_EDITOR_UI_CHECK(pickUpMarker(-1.0f));

    // Overlay は画像の上に留まり、押下後に外へ出ても Camera 操作や Pick に入力が漏れない
    CUE_EDITOR_UI_CHECK(cameraImage.Contains(toolbar->Rect().Min) &&
                        toolbar->Rect().Max.x <= cameraImage.Max.x && toolbar->Rect().Max.y <= cameraImage.Max.y);
    const auto toolPoint = toolbar->Rect().GetCenter();
    io.AddMousePosEvent(toolPoint.x, toolPoint.y);
    CUE_EDITOR_UI_CHECK(frame(*ui, app->document(), display).has_value());
    const auto expectNoAction = [&]
    {
        const auto result = frame(*ui, app->document(), display);
        return result.has_value() && result.try_value()->empty();
    };
    io.AddMouseWheelEvent(0.0f, 1.0f);
    CUE_EDITOR_UI_CHECK(expectNoAction());
    for (const auto button : {ImGuiMouseButton_Right, ImGuiMouseButton_Middle, ImGuiMouseButton_Left})
    {
        io.AddMousePosEvent(toolPoint.x, toolPoint.y);
        CUE_EDITOR_UI_CHECK(expectNoAction());
        io.AddMouseButtonEvent(button, true);
        CUE_EDITOR_UI_CHECK(expectNoAction());
        io.AddMousePosEvent(iconPoint.x, iconPoint.y);
        CUE_EDITOR_UI_CHECK(expectNoAction());
        io.AddMouseButtonEvent(button, false);
        CUE_EDITOR_UI_CHECK(expectNoAction());
    }
    const ImVec2 checkbox{toolbar->Pos.x + 12.0f, toolbar->Pos.y + 11.0f};
    io.AddMousePosEvent(checkbox.x, checkbox.y);
    CUE_EDITOR_UI_CHECK(expectNoAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(expectNoAction());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    CUE_EDITOR_UI_CHECK(expectNoAction() && !ui->view_visibility().showSceneGizmos);

    ImGui::SetWindowSize(sceneView, {100.0f, 145.0f});
    CUE_EDITOR_UI_CHECK(expectNoAction());
    const auto narrow = imageBounds();
    CUE_EDITOR_UI_CHECK(narrow.Contains(toolbar->Rect().Min) && toolbar->Rect().Max.x <= narrow.Max.x &&
                        toolbar->Rect().Max.y <= narrow.Max.y);
    return 0;
}

/// @brief Play 入力と Editor Camera が保存正本を触らず、実入力を専用要求に変換することを確認する
int test_play_view_ui()
{
    cue::EditorApplicationConfig config;
    unsigned nextId = 0;
    config.generateId = [&nextId]()
    {
        char text[37]{};
        std::snprintf(text, sizeof(text), "20000000-0000-4000-8000-%012u", ++nextId);
        return cue::Result<std::string>::success(text);
    };
    auto created = cue::EditorApplication::create(std::nullopt, std::move(config));
    CUE_EDITOR_UI_CHECK(created.has_value());
    auto application = created.take_value();
    auto cube = application->add_cube();
    CUE_EDITOR_UI_CHECK(cube.has_value());
    auto uiResult = cue::EditorUi::create();
    CUE_EDITOR_UI_CHECK(uiResult.has_value());
    auto ui = uiResult.take_value();
    auto original = application->document().scene().serialize();
    CUE_EDITOR_UI_CHECK(original.has_value());
    auto liveScene = application->document().scene().descriptor();
    liveScene.objects.back().transform->position.x = 11;
    cue::EditorUiContext display;
    display.sceneTextureId = 0xCE003;
    display.gameTextureId = 0xCE004;
    display.isPlaying = true;
    display.canStop = true;
    display.playSessionId = 17;
    display.playScene = &liveScene;
    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {display.displayWidth, display.displayHeight};
    io.DeltaTime = 1.0f / 60.0f;
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());

    // 実行失敗を表示しなくても通知を新しい順に表示し、本文の % をそのまま扱う
    const std::array history{std::string{"[Info] [test.Player] load 100%"}, std::string{"[Error] [test.Player] retry"}};
    display.script.logHistory = history;
    display.script.droppedLogs = 23;
    ImGui::NewFrame();
    ImGui::LogToBuffer();
    const auto logged = ui->draw(application->document(), display);
    const std::string output(context->LogBuffer.c_str());
    ImGui::LogFinish();
    ImGui::Render();
    const auto info = output.find(history.front());
    const auto error = output.find(history.back());
    CUE_EDITOR_UI_CHECK(logged.has_value() && output.find("23 messages omitted") != std::string::npos);
    CUE_EDITOR_UI_CHECK(error < info && info != std::string::npos);
    CUE_EDITOR_UI_CHECK(output.rfind(history.front()) == info && output.rfind(history.back()) == error);
    display.script.logHistory = {};
    display.script.droppedLogs = 0;

    // Live 値から始まる Scalar を編集し、Document の Begin / Preview / Commit を一件も発行しない
    auto *inspector = ImGui::FindWindowByName("Inspector##EditorInspector");
    CUE_EDITOR_UI_CHECK(inspector != nullptr);
    const float positionY = transform_field_y(*inspector, 0);
    const auto advance = [&]()
    {
        auto result = frame(*ui, application->document(), display);
        if (!result.has_value())
            return false;
        for (const auto &action : *result.try_value())
            if (action.kind != cue::EditorActionKind::SetPlayTransform)
                return false;
        return true;
    };
    io.AddMousePosEvent(inspector->WorkRect.GetCenter().x, positionY);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddMouseButtonEvent(0, true);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddMouseButtonEvent(0, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    CUE_EDITOR_UI_CHECK(advance());
    CUE_EDITOR_UI_CHECK(io.WantTextInput && !ui->is_game_input_captured());
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddKeyEvent(ImGuiKey_A, true);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddKeyEvent(ImGuiKey_A, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddInputCharactersUTF8("7.5");
    auto edited = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(edited.has_value() && edited.try_value()->size() == 1);
    CUE_EDITOR_UI_CHECK(edited.try_value()->front().kind == cue::EditorActionKind::SetPlayTransform);
    CUE_EDITOR_UI_CHECK(edited.try_value()->front().objectId == *cube.try_value());
    CUE_EDITOR_UI_CHECK(edited.try_value()->front().transform.position.x == 7.5f);
    liveScene.objects.back().transform->position.x = 123;
    CUE_EDITOR_UI_CHECK(advance());
    CUE_EDITOR_UI_CHECK(std::strcmp(context->InputTextState.GetText(), "7.5") == 0);
    io.AddKeyEvent(ImGuiKey_Escape, true);
    auto cancelled = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(cancelled.has_value() && cancelled.try_value()->size() == 1);
    CUE_EDITOR_UI_CHECK(cancelled.try_value()->front().kind == cue::EditorActionKind::SetPlayTransform);
    CUE_EDITOR_UI_CHECK(cancelled.try_value()->front().transform.position.x == 11);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    CUE_EDITOR_UI_CHECK(advance());
    display.playSessionId = 18;
    CUE_EDITOR_UI_CHECK(advance());

    // 2 枚を同時に表示し、Game View の操作は Editor Camera や Shortcut に伝播させない
    auto *view = ImGui::FindWindowByName("Scene View##EditorSceneView");
    auto *gameView = ImGui::FindWindowByName("Game View##EditorGameView");
    CUE_EDITOR_UI_CHECK(view != nullptr && gameView != nullptr);
    CUE_EDITOR_UI_CHECK(ui->view_visibility().isSceneVisible && ui->view_visibility().isGameVisible);
    CUE_EDITOR_UI_CHECK(has_texture(static_cast<ImTextureID>(display.sceneTextureId)) &&
                        has_texture(static_cast<ImTextureID>(display.gameTextureId)));
    const auto center = view->Rect().GetCenter();
    // 横長の出力に正方形を表示し、黒帯と画像中央でゲーム入力の捕捉が切り替わることを確認する
    cue::GameDisplayPreview preview{};
    preview.active = {1920, 1080, 60, cue::DisplayMode::Borderless, 0, 0, 1, 1};
    display.gameDisplay = &preview;
    CUE_EDITOR_UI_CHECK(advance());
    const auto image = texture_bounds(*gameView, static_cast<ImTextureID>(display.gameTextureId));
    CUE_EDITOR_UI_CHECK(image.GetHeight() > 10 && std::abs(image.GetWidth() - image.GetHeight()) < 1.5f);
    ImGui::FocusWindow(gameView);
    io.AddMousePosEvent(image.Min.x - 4, image.GetCenter().y);
    CUE_EDITOR_UI_CHECK(advance() && !ui->is_game_input_captured());
    io.AddMousePosEvent(image.GetCenter().x, image.GetCenter().y);
    CUE_EDITOR_UI_CHECK(advance() && ui->is_game_input_captured());
    const auto *viewport = gameView->Viewport;
    const auto pressed = ui->game_view_pointer_press(
        {(image.GetCenter().x - viewport->Pos.x) / viewport->Size.x,
         (image.GetCenter().y - viewport->Pos.y) / viewport->Size.y});
    CUE_EDITOR_UI_CHECK(pressed && std::abs(pressed->x - 0.5f) < 0.001f && std::abs(pressed->y - 0.5f) < 0.001f);
    CUE_EDITOR_UI_CHECK(!ui->game_view_pointer_press(
        {(image.Min.x - 4 - viewport->Pos.x) / viewport->Size.x,
         (image.GetCenter().y - viewport->Pos.y) / viewport->Size.y}));
    // 表示倍率・余白・表示比を変えても、製品のピクセル座標と同じ点を押せる
    const auto originalSize = gameView->Size;
    for (const auto settings : {cue::DisplaySettings{1280, 720}, cue::DisplaySettings{1920, 1080, 60,
                                   cue::DisplayMode::Windowed, 0, 0, 4, 3},
                                cue::DisplaySettings{1281, 719, 60, cue::DisplayMode::Windowed, 0, 0, 9, 16}})
    {
        preview.active = settings;
        ImGui::SetWindowSize(gameView, {originalSize.x * (settings.aspectWidth == 4 ? 0.75f : 1.0f), originalSize.y});
        CUE_EDITOR_UI_CHECK(advance());
        const auto bounds = texture_bounds(*gameView, static_cast<ImTextureID>(display.gameTextureId));
        const auto rect = cue::display_viewport(settings, settings.width, settings.height);
        const auto app = cue::game_pointer(rect.x + rect.width * 0.75f, rect.y + rect.height * 0.25f,
                                           {float(rect.x), float(rect.y), float(rect.width), float(rect.height)});
        CUE_EDITOR_UI_CHECK(app && bounds.GetWidth() > 10 && bounds.GetHeight() > 10);
        const ImVec2 point{bounds.Min.x + bounds.GetWidth() * 0.75f, bounds.Min.y + bounds.GetHeight() * 0.25f};
        io.AddMousePosEvent(point.x, point.y);
        CUE_EDITOR_UI_CHECK(advance() && ui->is_game_input_captured());
        const auto click = ui->game_view_pointer_press({(point.x - viewport->Pos.x) / viewport->Size.x,
                                                        (point.y - viewport->Pos.y) / viewport->Size.y});
        CUE_EDITOR_UI_CHECK(click && std::abs(click->x - (*app)[0]) < 0.001f &&
                            std::abs(click->y - (*app)[1]) < 0.001f);
    }
    ImGui::SetWindowSize(gameView, originalSize);
    display.gameDisplay = nullptr;
    CUE_EDITOR_UI_CHECK(advance());
    const auto gameCenter = gameView->Rect().GetCenter();
    ImGui::FocusWindow(gameView);
    io.AddMousePosEvent(gameCenter.x, gameCenter.y);
    CUE_EDITOR_UI_CHECK(advance() && ui->is_game_input_captured());
    io.AddMouseWheelEvent(0, 1);
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    CUE_EDITOR_UI_CHECK(advance() && ui->is_game_input_captured());
    io.AddKeyEvent(ImGuiKey_S, true);
    CUE_EDITOR_UI_CHECK(advance() && ui->is_game_input_captured());
    io.AddKeyEvent(ImGuiKey_S, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    CUE_EDITOR_UI_CHECK(advance());
    display.isUnsavedConfirmationRequested = true;
    CUE_EDITOR_UI_CHECK(advance() && !ui->is_game_input_captured());
    display.isUnsavedConfirmationRequested = false;
    CUE_EDITOR_UI_CHECK(advance());
    ImGui::FocusWindow(gameView);
    io.AddMousePosEvent(0, 0);
    CUE_EDITOR_UI_CHECK(advance() && !ui->is_game_input_captured());
    CUE_EDITOR_UI_CHECK(!application->document().is_transform_editing());

    // Play 中も Scene View の Wheel は Editor Camera だけを動かす
    ImGui::FocusWindow(view);
    io.AddMousePosEvent(center.x, center.y);
    CUE_EDITOR_UI_CHECK(advance() && !ui->is_game_input_captured());
    CUE_EDITOR_UI_CHECK(!ui->game_view_pointer());
    io.AddMouseWheelEvent(0, 1);
    auto camera = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(camera.has_value() && camera.try_value()->size() == 1);
    CUE_EDITOR_UI_CHECK(camera.try_value()->front().kind == cue::EditorActionKind::SetSceneViewCamera);
    const auto wheelTransform = camera.try_value()->front().transform;
    CUE_EDITOR_UI_CHECK(cue::math::nearly_equal(wheelTransform.position.z, 1.9f));
    display.sceneViewCamera = wheelTransform;
    display.isPlaying = false;
    CUE_EDITOR_UI_CHECK(advance() && !ui->is_game_input_captured());

    // 旧 DebugCamera と同じ感度で見回し、右 Drag 中の移動は Mouse のみで決まる
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddKeyEvent(ImGuiKey_W, true);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddMousePosEvent(center.x + 10, center.y + 10);
    auto rotated = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(rotated.has_value() && rotated.try_value()->size() == 1);
    const auto &rotationAction = rotated.try_value()->front();
    CUE_EDITOR_UI_CHECK(rotationAction.kind == cue::EditorActionKind::SetSceneViewCamera &&
                        rotationAction.transform.position == wheelTransform.position);
    const auto expected = cue::math::rotation_euler_xyz(
        cue::math::float3{cue::math::degrees_to_radians(-1.0f), cue::math::degrees_to_radians(-1.0f), 0});
    CUE_EDITOR_UI_CHECK(expected.has_value() &&
                        cue::math::nearly_equal(cue::math::dot(rotationAction.transform.rotation, *expected.try_value()),
                                                1.0f));
    io.AddKeyEvent(ImGuiKey_W, false);
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    CUE_EDITOR_UI_CHECK(advance());

    // 中 Drag の平行移動では、画像をつかむ向きに位置を変えて姿勢を保つ
    io.AddMouseButtonEvent(ImGuiMouseButton_Middle, true);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddMousePosEvent(center.x + 20, center.y + 20);
    auto panned = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(panned.has_value() && panned.try_value()->size() == 1);
    const auto &panAction = panned.try_value()->front();
    CUE_EDITOR_UI_CHECK(panAction.kind == cue::EditorActionKind::SetSceneViewCamera &&
                        panAction.transform.rotation == wheelTransform.rotation);
    CUE_EDITOR_UI_CHECK(cue::math::nearly_equal(panAction.transform.position.x, -1.0f) &&
                        cue::math::nearly_equal(panAction.transform.position.y, 1.0f) &&
                        panAction.transform.position.z == wheelTransform.position.z);
    io.AddMouseButtonEvent(ImGuiMouseButton_Middle, false);
    CUE_EDITOR_UI_CHECK(advance());

    io.AddMousePosEvent(0, 0);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseWheelEvent(0, 1);
    auto outside = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(outside.has_value() && outside.try_value()->empty());
    auto after = application->document().scene().serialize();
    CUE_EDITOR_UI_CHECK(after.has_value() && *after.try_value() == *original.try_value());
    CUE_EDITOR_UI_CHECK(application->shutdown().has_value());
    return 0;
}
} // namespace

/// @brief UI が正本を直接変えず、実入力を所有 Action と論理 Texture へ変換することを検証する
int main()
{
    CUE_EDITOR_UI_CHECK(test_camera_inspector_ui() == 0);
    CUE_EDITOR_UI_CHECK(test_animation_state_editor() == 0);
    CUE_EDITOR_UI_CHECK(test_animation_controller_ui() == 0);
    CUE_EDITOR_UI_CHECK(test_navigation_bake_ui() == 0);
    CUE_EDITOR_UI_CHECK(test_game_ui_editor() == 0);
    CUE_EDITOR_UI_CHECK(test_add_component_ui() == 0);
    CUE_EDITOR_UI_CHECK(test_prefab_source_ui() == 0);
    CUE_EDITOR_UI_CHECK(test_spline_editor() == 0);
    CUE_EDITOR_UI_CHECK(test_timeline_editor() == 0);
    CUE_EDITOR_UI_CHECK(test_scene_gizmos() == 0);
    CUE_EDITOR_UI_CHECK(test_unselected_editor() == 0);
    CUE_EDITOR_UI_CHECK(test_asset_browser_ui() == 0);
    CUE_EDITOR_UI_CHECK(test_material_inspector_ui() == 0);
    CUE_EDITOR_UI_CHECK(test_effect_editor() == 0);
    CUE_EDITOR_UI_CHECK(test_play_view_ui() == 0);
    cue::EditorApplicationConfig config;
    unsigned id = 0;
    auto content = cue::Path::create("/Content");
    CUE_EDITOR_UI_CHECK(content.has_value());
    config.contentRoot = content.take_value();
    config.generateId = [&id]()
    {
        char text[37]{};
        std::snprintf(text, sizeof(text), "10000000-0000-4000-8000-%012u", ++id);
        return cue::Result<std::string>::success(text);
    };
    auto applicationResult = cue::EditorApplication::create(std::nullopt, std::move(config));
    CUE_EDITOR_UI_CHECK(applicationResult.has_value());
    auto application = applicationResult.take_value();
    auto uiResult = cue::EditorUi::create();
    CUE_EDITOR_UI_CHECK(uiResult.has_value());
    auto ui = uiResult.take_value();
    cue::EditorUiContext display;
    display.sceneTextureId = 0xCE001;
    display.gameTextureId = 0xCE005;
    CUE_EDITOR_UI_CHECK(!ui->draw(application->document(), display).has_value());

    std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(),
                                                                            &ImGui::DestroyContext);
    CUE_EDITOR_UI_CHECK(context != nullptr);
    auto &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.DisplaySize = {display.displayWidth, display.displayHeight};
    io.DeltaTime = 1.0f / 60.0f;
    CUE_EDITOR_UI_CHECK(io.Fonts->Build());
    // GPU を使わない Fixture なので Font Atlas にも識別用の論理 ID だけを与える
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    auto idle = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(idle.has_value() && idle.try_value()->empty());
    CUE_EDITOR_UI_CHECK(has_texture(static_cast<ImTextureID>(display.sceneTextureId)));
    // 同じ Dock の非選択 Tab は画像も描画要求も生成しない
    CUE_EDITOR_UI_CHECK(ui->view_visibility().isSceneVisible && !ui->view_visibility().isGameVisible);
    CUE_EDITOR_UI_CHECK(!has_texture(static_cast<ImTextureID>(display.gameTextureId)));
    auto *gameTab = ImGui::FindWindowByName("Game View##EditorGameView");
    auto *sceneTab = ImGui::FindWindowByName("Scene View##EditorSceneView");
    CUE_EDITOR_UI_CHECK(gameTab && sceneTab);
    ImGui::FocusWindow(gameTab);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(!ui->view_visibility().isSceneVisible && ui->view_visibility().isGameVisible);
    CUE_EDITOR_UI_CHECK(!has_texture(static_cast<ImTextureID>(display.sceneTextureId)) &&
                        has_texture(static_cast<ImTextureID>(display.gameTextureId)));
    ImGui::FocusWindow(sceneTab);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());

    // 初回 Frame と旧 Layout のどちらでも Menu の表示・入力領域を各 Panel が覆わない
    auto *menu = ImGui::FindWindowByName("##MainMenuBar");
    CUE_EDITOR_UI_CHECK(menu && menu->Active && menu->DrawList->VtxBuffer.Size > 0);
    const float menuBottom = menu->Pos.y + menu->Size.y;
    for (const char *name :
         {"Hierarchy###Objects##EditorObjects", "Inspector##EditorInspector", "Scene View##EditorSceneView",
          "EditorDockSpace"})
    {
        auto *panel = ImGui::FindWindowByName(name);
        CUE_EDITOR_UI_CHECK(panel && panel->Pos.y >= menuBottom);
        if (std::strcmp(name, "EditorDockSpace") != 0)
        {
            ImGui::SetWindowPos(name, {panel->Pos.x, 0});
            ImGui::SetWindowSize(name, {panel->Size.x, 4000});
        }
    }
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    // SetWindowSize は次の Begin で確定するため、旧 Layout の補正後にもう一 Frame 進める
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    const auto *status = ImGui::FindWindowByName("Status##EditorStatus");
    CUE_EDITOR_UI_CHECK(status != nullptr);
    for (const char *name :
         {"Hierarchy###Objects##EditorObjects", "Inspector##EditorInspector", "Scene View##EditorSceneView"})
    {
        const auto *panel = ImGui::FindWindowByName(name);
        CUE_EDITOR_UI_CHECK(panel->Pos.y >= menuBottom);
        CUE_EDITOR_UI_CHECK(panel->Pos.y + panel->Size.y <= status->Pos.y);
    }

    // Edit Menu を Mouse で開き、Add Cube が Document を直接変更せず要求を返すことを確認する
    const auto &style = ImGui::GetStyle();
    const float editX = menu->Pos.x + style.FramePadding.x + style.ItemSpacing.x * 3 +
                        ImGui::CalcTextSize("File").x + ImGui::CalcTextSize("Edit").x * 0.5f;
    io.AddMousePosEvent(editX, menu->Pos.y + menu->Size.y * 0.5f);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(0, true);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(0, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    const auto &popupStack = context->OpenPopupStack;
    CUE_EDITOR_UI_CHECK(!popupStack.empty() && popupStack.back().Window && popupStack.back().Window->Active);
    ImGui::ActivateItemByID(ImHashStr("Add Cube", 0, popupStack.back().Window->ID));
    const auto beforeCount = application->document().scene().descriptor().objects.size();
    auto clicked = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(clicked.has_value() && clicked.try_value()->size() == 1);
    CUE_EDITOR_UI_CHECK(clicked.try_value()->front().kind == cue::EditorActionKind::AddCube);
    CUE_EDITOR_UI_CHECK(application->document().scene().descriptor().objects.size() == beforeCount);

    // 適用は UI 構築の外側だけで行い、次の Frame が確定済みの Object を表示する
    auto cube = application->add_cube();
    CUE_EDITOR_UI_CHECK(cube.has_value());
    ui->reset();
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());

    const auto *hierarchy = ImGui::FindWindowByName("Hierarchy###Objects##EditorObjects");
    CUE_EDITOR_UI_CHECK(hierarchy != nullptr);
    // 少数の Object でも下端まで交互色が続き、背景だけでは Scroll 範囲が増えない
    CUE_EDITOR_UI_CHECK(has_hierarchy_bottom_stripe(*hierarchy) && hierarchy->ScrollMax.y == 0);
    const auto &vertices = hierarchy->DrawList->VtxBuffer;
    const auto selection = ImGui::GetColorU32(ImGuiCol_Header);
    CUE_EDITOR_UI_CHECK(std::any_of(vertices.begin(), vertices.end(), [selection](const auto &a_vertex) {
        return a_vertex.col == selection;
    }));
    // Camera と Cube の行は、先頭の Glyph と Component の Glyph を別の色で描く
    const auto objectIcon = ImGui::GetColorU32(IM_COL32(255, 159, 67, 255));
    const auto componentIcon = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    CUE_EDITOR_UI_CHECK(std::count_if(vertices.begin(), vertices.end(), [objectIcon](const auto &a_vertex) {
        return a_vertex.col == objectIcon;
    }) == 8);
    CUE_EDITOR_UI_CHECK(std::count_if(vertices.begin(), vertices.end(), [componentIcon](const auto &a_vertex) {
        return a_vertex.col == componentIcon;
    }) == 16);

    // 背景に Row を描いた空白でも、Hierarchy 全体の右クリック Menu が開く
    io.AddMousePosEvent(hierarchy->InnerClipRect.GetCenter().x, hierarchy->InnerClipRect.GetCenter().y);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(!popupStack.empty() && popupStack.back().Window && popupStack.back().Window->Active);
    ImGui::ActivateItemByID(ImHashStr("Add Cube", 0, popupStack.back().Window->ID));
    const auto addFromBackground = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(addFromBackground.has_value() && addFromBackground.try_value()->size() == 1 &&
                        addFromBackground.try_value()->front().kind == cue::EditorActionKind::AddCube);

    // 選択中の Cube と別の行を右クリックし、行の ID を削除要求に含める
    const auto firstRow = hierarchy->DC.CursorStartPos;
    io.AddMousePosEvent(firstRow.x + 8, firstRow.y + ImGui::GetTextLineHeight() * 0.5f);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(!popupStack.empty() && popupStack.back().Window && popupStack.back().Window->Active);
    ImGui::ActivateItemByID(ImHashStr("Delete", 0, popupStack.back().Window->ID));
    auto deleted = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(deleted.has_value() && deleted.try_value()->size() == 1);
    const auto &objects = application->document().scene().descriptor().objects;
    const auto &deleteAction = deleted.try_value()->front();
    CUE_EDITOR_UI_CHECK(deleteAction.kind == cue::EditorActionKind::DeleteObject &&
                        deleteAction.objectId == objects.front().objectId);
    CUE_EDITOR_UI_CHECK(objects.size() == beforeCount + 1 && application->document().selected_object_id() == *cube.try_value());

    // ダブルクリックは同じ行で名前入力を開き、Enter だけが変更要求を返す
    CUE_EDITOR_UI_CHECK(application->select_object(objects.front().objectId).has_value());
    io.AddMousePosEvent(firstRow.x + 58, firstRow.y + ImGui::GetTextLineHeight() * 0.5f);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    for (int click = 0; click < 2; ++click)
    {
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    }
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddInputCharactersUTF8("Renamed Camera");
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddKeyEvent(ImGuiKey_Enter, true);
    const auto renamed = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(renamed.has_value() && renamed.try_value()->size() == 1);
    const auto &renameAction = renamed.try_value()->front();
    CUE_EDITOR_UI_CHECK(renameAction.kind == cue::EditorActionKind::RenameObject &&
                        renameAction.objectId == objects.front().objectId && renameAction.objectName == "Renamed Camera");
    io.AddKeyEvent(ImGuiKey_Enter, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());

    // 子の行は展開中だけ選択でき、折り畳みでは同じ座標が空白のままになる
    const std::string cameraId = objects.front().objectId;
    auto &treeLineStyle = ImGui::GetStyle().Colors[ImGuiCol_TreeLines];
    const auto originalTreeLineStyle = treeLineStyle;
    treeLineStyle = {0.28f, 0.63f, 0.83f, 1.0f};
    const auto treeLineColor = ImGui::GetColorU32(ImGuiCol_TreeLines);
    const auto hasTreeLines = [&]
    {
        const auto &vertices = hierarchy->DrawList->VtxBuffer;
        return std::any_of(vertices.begin(), vertices.end(), [treeLineColor](const auto &a_vertex) {
            return a_vertex.col == treeLineColor;
        });
    };
    CUE_EDITOR_UI_CHECK(application->reparent_object(*cube.try_value(), cameraId).has_value());
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(hasTreeLines());
    const float rowHeight = ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2.0f;
    const float childRowY = firstRow.y + rowHeight + ImGui::GetTextLineHeight() * 0.5f;
    io.AddMousePosEvent(firstRow.x + 70, childRowY);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    auto selectedChild = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(selectedChild.has_value() && selectedChild.try_value()->size() == 1 &&
                        selectedChild.try_value()->front().kind == cue::EditorActionKind::SelectObject &&
                        selectedChild.try_value()->front().objectId == *cube.try_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMousePosEvent(firstRow.x + 7, firstRow.y + ImGui::GetTextLineHeight() * 0.5f);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMousePosEvent(firstRow.x + 70, childRowY);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    const auto collapsed = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(collapsed.has_value() && collapsed.try_value()->empty());
    CUE_EDITOR_UI_CHECK(!hasTreeLines());
    treeLineStyle = originalTreeLineStyle;
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(application->undo().has_value());
    CUE_EDITOR_UI_CHECK(application->select_object(*cube.try_value()).has_value());

    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(ImGuiKey_S, true);
    auto save = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(save.has_value() && save.try_value()->size() == 1);
    CUE_EDITOR_UI_CHECK(save.try_value()->front().kind == cue::EditorActionKind::SaveScene);
    CUE_EDITOR_UI_CHECK(application->document().is_dirty());
    io.AddKeyEvent(ImGuiKey_S, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());

    auto *inspector = ImGui::FindWindowByName("Inspector##EditorInspector");
    CUE_EDITOR_UI_CHECK(inspector != nullptr);
    // Position・Rotation・Scale の 3 行に X / Y / Z のマーカーが描かれる
    for (const auto marker : {IM_COL32(240, 20, 20, 255), IM_COL32(20, 240, 20, 255), IM_COL32(20, 20, 240, 255)})
    {
        const auto color = ImGui::GetColorU32(marker);
        const auto &vertices = inspector->DrawList->VtxBuffer;
        CUE_EDITOR_UI_CHECK(std::count_if(vertices.begin(), vertices.end(), [color](const ImDrawVert &a_vertex)
        {
            return a_vertex.col == color;
        }) >= 12);
    }
    // 名前の下書きは Escape で破棄し、Enter で確定した変更だけを Undo に積む
    const auto originalName = application->document().scene().descriptor().objects.back().name;
    const auto focusName = [&]
    {
        io.AddMousePosEvent(inspector->WorkRect.GetCenter().x,
                            inspector->DC.CursorStartPos.y + ImGui::GetFrameHeight() * 0.5f);
        CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
        io.AddMouseButtonEvent(0, true);
        CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
        io.AddMouseButtonEvent(0, false);
        CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
        return 0;
    };
    CUE_EDITOR_UI_CHECK(focusName() == 0);
    io.AddInputCharactersUTF8("Discard this name");
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(std::strcmp(context->InputTextState.GetText(), "Discard this name") == 0);
    io.AddKeyEvent(ImGuiKey_Escape, true);
    const auto cancelledName = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(cancelledName.has_value() && cancelledName.try_value()->empty());
    io.AddKeyEvent(ImGuiKey_Escape, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(application->document().scene().descriptor().objects.back().name == originalName);
    CUE_EDITOR_UI_CHECK(focusName() == 0);
    io.AddInputCharactersUTF8("Inspector Cube");
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddKeyEvent(ImGuiKey_Enter, true);
    const auto confirmedName = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(confirmedName.has_value() && confirmedName.try_value()->size() == 1);
    const auto &inspectorRename = confirmedName.try_value()->front();
    CUE_EDITOR_UI_CHECK(inspectorRename.kind == cue::EditorActionKind::RenameObject &&
                        inspectorRename.objectId == *cube.try_value() && inspectorRename.objectName == "Inspector Cube");
    CUE_EDITOR_UI_CHECK(application->rename_object(inspectorRename.objectId, inspectorRename.objectName).has_value());
    CUE_EDITOR_UI_CHECK(application->document().scene().descriptor().objects.back().name == "Inspector Cube");
    CUE_EDITOR_UI_CHECK(application->undo().has_value());
    CUE_EDITOR_UI_CHECK(application->document().scene().descriptor().objects.back().name == originalName);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());

    // Rotation の実数値入力へ nan を入力しても、Editor を停止せず有効な姿勢を維持する
    const auto rotationBefore = application->document().scene().descriptor().objects.back().transform->rotation;
    const auto revisionBefore = application->document().revision();
    bool sawBegin = false;
    bool sawCommit = false;
    bool sawCancel = false;
    unsigned cancelCount = 0;
    const auto advance = [&]()
    {
        auto result = frame(*ui, application->document(), display);
        if (!result.has_value())
            return false;
        for (const auto &action : *result.try_value())
        {
            switch (action.kind)
            {
            case cue::EditorActionKind::BeginTransformEdit:
                sawBegin = true;
                if (!application->begin_transform_edit(action.objectId).has_value())
                    return false;
                break;
            case cue::EditorActionKind::PreviewTransform:
                if (!application->preview_transform(action.transform).has_value())
                    return false;
                break;
            case cue::EditorActionKind::CommitTransformEdit:
                sawCommit = true;
                if (!application->commit_transform_edit().has_value())
                    return false;
                break;
            case cue::EditorActionKind::CancelTransformEdit:
                sawCancel = true;
                ++cancelCount;
                if (!application->cancel_transform_edit().has_value())
                    return false;
                break;
            default:
                return false;
            }
        }
        return true;
    };
    const auto selectRotationInput = [&]
    {
        const float rotationY = transform_field_y(*inspector, 1);
        io.AddMousePosEvent(inspector->WorkRect.GetCenter().x, rotationY);
        CUE_EDITOR_UI_CHECK(advance());
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        CUE_EDITOR_UI_CHECK(advance());
        io.AddMouseButtonEvent(0, true);
        CUE_EDITOR_UI_CHECK(advance());
        io.AddMouseButtonEvent(0, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        CUE_EDITOR_UI_CHECK(advance());
        CUE_EDITOR_UI_CHECK(io.WantTextInput);
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        CUE_EDITOR_UI_CHECK(advance());
        io.AddKeyEvent(ImGuiKey_A, true);
        CUE_EDITOR_UI_CHECK(advance());
        io.AddKeyEvent(ImGuiKey_A, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        CUE_EDITOR_UI_CHECK(advance());
        return 0;
    };
    CUE_EDITOR_UI_CHECK(selectRotationInput() == 0);
    io.AddInputCharactersUTF8("nan");
    CUE_EDITOR_UI_CHECK(advance());
    CUE_EDITOR_UI_CHECK(std::strcmp(context->InputTextState.GetText(), "nan") == 0);
    io.AddKeyEvent(ImGuiKey_Enter, true);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddKeyEvent(ImGuiKey_Enter, false);
    CUE_EDITOR_UI_CHECK(advance());
    CUE_EDITOR_UI_CHECK(sawBegin && sawCommit && !application->document().is_transform_editing());
    CUE_EDITOR_UI_CHECK(application->document().revision() == revisionBefore);
    CUE_EDITOR_UI_CHECK(application->document().scene().descriptor().objects.back().transform->rotation ==
                        rotationBefore);

    // Enter を押す前に有効な入力が正本 Draft と Preview に反映され、Escape で開始値へ戻る
    const auto revisionBeforeLiveInput = application->document().revision();
    sawBegin = false;
    sawCommit = false;
    CUE_EDITOR_UI_CHECK(selectRotationInput() == 0);
    io.AddInputCharactersUTF8("30");
    CUE_EDITOR_UI_CHECK(advance());
    CUE_EDITOR_UI_CHECK(std::strcmp(context->InputTextState.GetText(), "30") == 0);
    CUE_EDITOR_UI_CHECK(sawBegin && !sawCommit && application->document().is_transform_editing());
    CUE_EDITOR_UI_CHECK(application->document().revision() > revisionBeforeLiveInput);
    const auto draftRotation = application->document().scene().descriptor().objects.back().transform->rotation;
    CUE_EDITOR_UI_CHECK(draftRotation != rotationBefore);
    CUE_EDITOR_UI_CHECK(application->has_preview() && application->preview_instance());
    auto previewTransform = application->read_preview_transform(*cube.try_value());
    CUE_EDITOR_UI_CHECK(previewTransform.has_value());
    CUE_EDITOR_UI_CHECK(previewTransform.try_value()->rotation == draftRotation);
    io.AddKeyEvent(ImGuiKey_Escape, true);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddKeyEvent(ImGuiKey_Escape, false);
    CUE_EDITOR_UI_CHECK(advance());
    if (!(sawCancel && !sawCommit && !application->document().is_transform_editing()))
        std::fprintf(stderr, "Escape state: cancel=%d commit=%d editing=%d active=%u text=%s\n", sawCancel, sawCommit,
                     application->document().is_transform_editing(), context->ActiveId,
                     context->InputTextState.GetText());
    CUE_EDITOR_UI_CHECK(sawCancel && cancelCount == 1 && !sawCommit && !application->document().is_transform_editing());
    CUE_EDITOR_UI_CHECK(application->document().scene().descriptor().objects.back().transform->rotation ==
                        rotationBefore);
    auto restoredPreview = application->read_preview_transform(*cube.try_value());
    CUE_EDITOR_UI_CHECK(restoredPreview.has_value() && restoredPreview.try_value()->rotation == rotationBefore);

    // 同じ Inspector から操作を確定し、回転の表示形式と保存形式をまたぐ Round-trip を検証する
    sawCommit = false;
    CUE_EDITOR_UI_CHECK(selectRotationInput() == 0);
    io.AddInputCharactersUTF8("30");
    CUE_EDITOR_UI_CHECK(advance());
    io.AddKeyEvent(ImGuiKey_Enter, true);
    CUE_EDITOR_UI_CHECK(advance());
    io.AddKeyEvent(ImGuiKey_Enter, false);
    CUE_EDITOR_UI_CHECK(advance());
    CUE_EDITOR_UI_CHECK(sawCommit && !application->document().is_transform_editing());
    const auto committedRotation = application->document().scene().descriptor().objects.back().transform->rotation;
    CUE_EDITOR_UI_CHECK(committedRotation == draftRotation);
    cue::tests::EditorMemoryFiles sceneFiles;
    auto savePath = cue::Path::create("/Content/Scenes/Transform.cuescene");
    CUE_EDITOR_UI_CHECK(savePath.has_value() && application->save_scene(sceneFiles, *savePath.try_value()).has_value());
    const auto &saved = sceneFiles.entries.at(savePath.try_value()->utf8()).text;
    CUE_EDITOR_UI_CHECK(saved.find("transform.rotation=") != std::string::npos &&
                        saved.find("transform.worldMatrix") == std::string::npos &&
                        saved.find("transform.dirty") == std::string::npos);

    // Transform を折りたたんだ後に編集 Transaction が残らず、最後の有効値を Undo できる
    CUE_EDITOR_UI_CHECK(selectRotationInput() == 0);
    io.AddInputCharactersUTF8("45");
    CUE_EDITOR_UI_CHECK(advance() && application->document().is_transform_editing());
    const auto transformHeader = inspector->GetID("###InspectorTransform");
    ImGui::ActivateItemByID(transformHeader);
    CUE_EDITOR_UI_CHECK(advance() && advance());
    CUE_EDITOR_UI_CHECK(inspector->StateStorage.GetInt(transformHeader, -1) == 0 &&
                        !application->document().is_transform_editing());
    CUE_EDITOR_UI_CHECK(application->document().scene().descriptor().objects.back().transform->rotation !=
                        committedRotation);
    CUE_EDITOR_UI_CHECK(application->undo().has_value());
    CUE_EDITOR_UI_CHECK(application->document().scene().descriptor().objects.back().transform->rotation ==
                        committedRotation);

    // 見えているだけでなく File Menu を実 Mouse 入力で開けることを確認する
    io.AddMousePosEvent(menu->Pos.x + 12, menu->Pos.y + menu->Size.y * 0.5f);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(0, true);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddMouseButtonEvent(0, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
    io.AddKeyEvent(ImGuiKey_Escape, true);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddKeyEvent(ImGuiKey_Escape, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());

    display.isSceneViewEnabled = false;
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(!has_texture(static_cast<ImTextureID>(display.sceneTextureId)));

    // 未保存 Modal は Frame を止めず、選択だけを一度返す。背景の編集や Shortcut は通さない
    auto beforeModal = application->document().scene().serialize();
    CUE_EDITOR_UI_CHECK(beforeModal.has_value());
    const auto textBeforeModal = beforeModal.take_value();
    const cue::EditorActionKind responses[] = {
        cue::EditorActionKind::ConfirmSaveChanges, cue::EditorActionKind::ConfirmDiscardChanges,
        cue::EditorActionKind::CancelDocumentChange, cue::EditorActionKind::CancelDocumentChange,
        cue::EditorActionKind::CancelDocumentChange};
    for (int choice = 0; choice < 5; ++choice)
    {
        display.isUnsavedConfirmationRequested = false;
        auto resumed = frame(*ui, application->document(), display);
        CUE_EDITOR_UI_CHECK(resumed.has_value() && resumed.try_value()->empty());
        display.isUnsavedConfirmationRequested = true;
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(ImGuiKey_S, true);
        auto opening = frame(*ui, application->document(), display);
        CUE_EDITOR_UI_CHECK(opening.has_value() && opening.try_value()->empty());
        io.AddKeyEvent(ImGuiKey_S, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        auto waiting = frame(*ui, application->document(), display);
        CUE_EDITOR_UI_CHECK(waiting.has_value() && waiting.try_value()->empty());
        auto *popup = ImGui::FindWindowByName("Save changes?##EditorUnsavedChanges");
        CUE_EDITOR_UI_CHECK(popup && popup->Active && popup->Flags & ImGuiWindowFlags_Modal);

        io.AddMousePosEvent(editX, menu->Pos.y + menu->Size.y * 0.5f);
        CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
        io.AddMouseButtonEvent(0, true);
        auto blockedDown = frame(*ui, application->document(), display);
        CUE_EDITOR_UI_CHECK(blockedDown.has_value() && blockedDown.try_value()->empty());
        io.AddMouseButtonEvent(0, false);
        auto blockedClick = frame(*ui, application->document(), display);
        CUE_EDITOR_UI_CHECK(blockedClick.has_value() && blockedClick.try_value()->empty());

        cue::Result<std::vector<cue::EditorAction>> response = cue::Result<std::vector<cue::EditorAction>>::success({});
        if (choice < 3 || choice == 4)
        {
            const ImVec2 point = choice == 4
                                     ? ImVec2{popup->Pos.x + popup->Size.x - ImGui::GetStyle().FramePadding.x -
                                                  ImGui::GetFontSize() * 0.5f,
                                              popup->Pos.y + popup->TitleBarHeight * 0.5f}
                                     : ImVec2{popup->DC.CursorStartPos.x + 50 +
                                                  static_cast<float>(choice) * (100 + ImGui::GetStyle().ItemSpacing.x),
                                              popup->DC.CursorPosPrevLine.y + ImGui::GetFrameHeight() * 0.5f};
            io.AddMousePosEvent(point.x, point.y);
            CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
            io.AddMouseButtonEvent(0, true);
            auto pressed = frame(*ui, application->document(), display);
            CUE_EDITOR_UI_CHECK(pressed.has_value() && pressed.try_value()->empty());
            io.AddMouseButtonEvent(0, false);
            response = frame(*ui, application->document(), display);
        }
        else
        {
            io.AddKeyEvent(ImGuiKey_Escape, true);
            response = frame(*ui, application->document(), display);
        }
        CUE_EDITOR_UI_CHECK(response.has_value() && response.try_value()->size() == 1);
        CUE_EDITOR_UI_CHECK(response.try_value()->front().kind == responses[choice]);
        io.AddKeyEvent(ImGuiKey_Escape, false);
        auto answered = frame(*ui, application->document(), display);
        CUE_EDITOR_UI_CHECK(answered.has_value() && answered.try_value()->empty());
        CUE_EDITOR_UI_CHECK(!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
    }
    // Host 側の取消でも Popup を残さず、次の要求を新しい確認として受け付ける
    display.isUnsavedConfirmationRequested = false;
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    // Project 未選択でも開く操作を提供し、Scene の保存・編集 Shortcut を発行しない
    display.isProjectOpen = false;
    display.canOpenProject = true;
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(!has_texture(static_cast<ImTextureID>(display.sceneTextureId)));
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(ImGuiMod_Shift, true);
    io.AddKeyEvent(ImGuiKey_O, true);
    auto openProject = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(openProject.has_value() && openProject.try_value()->size() == 1);
    CUE_EDITOR_UI_CHECK(openProject.try_value()->front().kind == cue::EditorActionKind::OpenProject);
    io.AddKeyEvent(ImGuiKey_O, false);
    io.AddKeyEvent(ImGuiMod_Shift, false);
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddKeyEvent(ImGuiKey_S, true);
    auto noProjectSave = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(noProjectSave.has_value() && noProjectSave.try_value()->empty());
    io.AddKeyEvent(ImGuiKey_S, false);
    io.AddKeyEvent(ImGuiMod_Shift, true);
    display.canOpenProject = false;
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddKeyEvent(ImGuiKey_O, true);
    auto unavailableOpen = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(unavailableOpen.has_value() && unavailableOpen.try_value()->empty());
    io.AddKeyEvent(ImGuiKey_O, false);
    io.AddKeyEvent(ImGuiMod_Shift, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    display.isProjectOpen = true;
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    display.isUnsavedConfirmationRequested = true;
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    display.isUnsavedConfirmationRequested = false;
    auto aborted = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(aborted.has_value() && aborted.try_value()->empty());
    CUE_EDITOR_UI_CHECK(!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
    // 応答の消費直後に次の要求が来ても、false Frame なしで確認を再表示する
    display.isUnsavedConfirmationRequested = true;
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    io.AddKeyEvent(ImGuiKey_Escape, true);
    auto cancelBeforeReopen = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(cancelBeforeReopen.has_value() && cancelBeforeReopen.try_value()->size() == 1);
    CUE_EDITOR_UI_CHECK(cancelBeforeReopen.try_value()->front().kind == cue::EditorActionKind::CancelDocumentChange);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    ui->reset();
    auto reopened = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(reopened.has_value() && reopened.try_value()->empty());
    CUE_EDITOR_UI_CHECK(ImGui::FindWindowByName("Save changes?##EditorUnsavedChanges")->Active);
    // 表示中の reset でも、次の描画境界で旧 Modal を閉じる
    ui->reset();
    display.isUnsavedConfirmationRequested = false;
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    CUE_EDITOR_UI_CHECK(!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    // 初回表示と同じ Frame の Escape も取りこぼさない
    display.isUnsavedConfirmationRequested = true;
    io.AddKeyEvent(ImGuiKey_Escape, true);
    auto immediateCancel = frame(*ui, application->document(), display);
    CUE_EDITOR_UI_CHECK(immediateCancel.has_value() && immediateCancel.try_value()->size() == 1);
    CUE_EDITOR_UI_CHECK(immediateCancel.try_value()->front().kind == cue::EditorActionKind::CancelDocumentChange);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    display.isUnsavedConfirmationRequested = false;
    CUE_EDITOR_UI_CHECK(frame(*ui, application->document(), display).has_value());
    auto afterModal = application->document().scene().serialize();
    CUE_EDITOR_UI_CHECK(afterModal.has_value() && *afterModal.try_value() == textBeforeModal);
    CUE_EDITOR_UI_CHECK(application->open_scene(sceneFiles, *savePath.try_value()).has_value() &&
                        !application->document().is_dirty());
    CUE_EDITOR_UI_CHECK(application->document().scene().descriptor().objects.back().transform->rotation ==
                        committedRotation);
    CUE_EDITOR_UI_CHECK(application->shutdown().has_value());
    return 0;
}
