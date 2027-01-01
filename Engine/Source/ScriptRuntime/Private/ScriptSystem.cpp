#include <ScriptRuntime/ScriptSystem.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <list>
#include <limits>
#include <memory_resource>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>

#include <Profiler/CpuZone.h>
#include <Profiler/ScriptTrace.h>

#include <Assets/DataTable.h>
#include <Assets/ResourceManager.h>
#include <Foundation/CpuMemory.h>
#include <Foundation/Utf8.h>
#include <Foundation/Uuid.h>
#include <Jobs/JobSystem.h>
#include <RenderData/AnimationController.h>
#include <Runtime/CameraScreen.h>
#include <Runtime/Components/AudioSourceComponent.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/GameUiComponent.h>
#include <Runtime/Components/NavigationComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/SplineComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/Scene.h>
#include <ScriptRuntime/ScriptJobs.h>

#include "ScriptEffect.h"
#include "ScriptVisual.h"

namespace cue
{
static_assert(k_maxDataTableNameBytes <= k_maxGameUiTextBytes);
static_assert(static_cast<std::uint32_t>(CollisionPhase::Enter) == CUE_SCRIPT_COLLISION_ENTER);
static_assert(static_cast<std::uint32_t>(CollisionPhase::Stay) == CUE_SCRIPT_COLLISION_STAY);
static_assert(static_cast<std::uint32_t>(CollisionPhase::Exit) == CUE_SCRIPT_COLLISION_EXIT);
static_assert(static_cast<std::uint32_t>(ScriptAudioBus::Master) == CUE_SCRIPT_AUDIO_MASTER);
static_assert(static_cast<std::uint32_t>(ScriptAudioBus::Bgm) == CUE_SCRIPT_AUDIO_BGM);
static_assert(static_cast<std::uint32_t>(ScriptAudioBus::Sfx) == CUE_SCRIPT_AUDIO_SFX);
static_assert(static_cast<std::uint32_t>(AnimationParameterKind::Float) == CUE_SCRIPT_ANIMATION_FLOAT);
static_assert(static_cast<std::uint32_t>(AnimationParameterKind::Int) == CUE_SCRIPT_ANIMATION_INT);
static_assert(static_cast<std::uint32_t>(AnimationParameterKind::Bool) == CUE_SCRIPT_ANIMATION_BOOL);
static_assert(static_cast<std::uint32_t>(AnimationParameterKind::Trigger) == CUE_SCRIPT_ANIMATION_TRIGGER);

namespace
{
/// @brief Callback の固定長診断を例外なしで組み立てる
CueScriptStatus status(std::uint32_t a_code, std::string_view a_message = {}) noexcept
{
    CueScriptStatus result{};
    result.code = a_code;
    const auto length = (std::min)(a_message.size(), sizeof(result.message) - 1);
    if (length)
    {
        std::memcpy(result.message, a_message.data(), length);
    }
    return result;
}
/// @brief Engine の Result を境界内で固定長の Status へ変換する
CueScriptStatus status(const Error &a_error) noexcept
{
    return status(a_error.category == ErrorCategory::Fatal             ? 3u
                  : a_error.category == ErrorCategory::PlatformFailure ? 2u
                                                                       : 1u,
                  a_error.operation);
}
/// @brief Game Module の Status を所有 Result へ変換する
Result<void> checked(CueScriptStatus a_status)
{
    if (a_status.code == 0)
    {
        return Result<void>::success();
    }
    const auto end = std::find(std::begin(a_status.message), std::end(a_status.message), '\0');
    return Result<void>::failure({a_status.code == 1   ? ErrorCategory::InvalidArgument
                                  : a_status.code == 2 ? ErrorCategory::PlatformFailure
                                                       : ErrorCategory::Fatal,
                                  "Script:" + std::string(a_status.message, end), a_status.code});
}
/// @brief World を借用せず、ABI の値から内部 Handle を復元する
EntityHandle entity(CueScriptEntity a_value) noexcept
{
    return {a_value.world, a_value.index, a_value.generation};
}
/// @brief World の生 Pointer を渡さず Handle の値だけを複写する
CueScriptEntity entity(EntityHandle a_value) noexcept
{
    return {a_value.world, a_value.index, a_value.generation};
}
/// @brief 文字列を Callback 中だけ借用する
CueScriptString text(std::string_view a_value) noexcept
{
    return {a_value.data(), static_cast<std::uint32_t>(a_value.size())};
}

/// @brief 旧 ABI の数値・真偽値と、Version 9 から追加した値の Setter を振り分ける
Result<void> set_module_property(const CueScriptModuleApi &a_api, CueScriptInstance a_instance,
                                 const ScriptPropertyValue &a_value, bool *a_startedSetter = nullptr)
{
    const auto kind = static_cast<std::uint32_t>(a_value.kind);
    const auto id = text(a_value.propertyId);
    if (a_value.kind == ScriptPropertyKind::Number || a_value.kind == ScriptPropertyKind::Boolean)
    {
        const auto result =
            a_api.set_property(a_api.context, a_instance, id, {kind, a_value.number, a_value.boolean ? 1u : 0u});
        // 旧 Module や任意の Setter の入力エラーから、副作用の有無を推測しない
        if (a_api.abiVersion > CUE_SCRIPT_ABI_VERSION_27 && a_value.kind == ScriptPropertyKind::Number &&
            result.code == CUE_SCRIPT_PROPERTY_RANGE_REJECTED)
        {
            if (a_startedSetter)
            {
                *a_startedSetter = false;
            }
            const auto end = std::find(std::begin(result.message), std::end(result.message), '\0');
            return Result<void>::failure({ErrorCategory::InvalidArgument,
                                          "Script.property_number_range: " + std::string(result.message, end),
                                          result.code});
        }
        return checked(result);
    }
    if (a_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_8 || !a_api.set_extended_property)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.property_abi"});
    }
    CueScriptPropertyData data{text(a_value.text), {}};
    std::copy(a_value.vector.begin(), a_value.vector.end(), data.vector);
    return checked(a_api.set_extended_property(a_api.context, a_instance, id, kind, &data));
}
} // namespace

struct ScriptSystem::State final
{
    struct Record final
    {
        EntityHandle entity;
        ScriptDescriptor descriptor;
        std::optional<SceneInstanceHandle> scene;
        CueScriptInstance token = 0;
        bool hasStarted = false;
        bool hasStopped = false;
        bool isReady = false;
        bool isActive = false;
        // 旧 Module は従来の入口だけを実行し、新しい phase へ入らない
        std::uint32_t callbacks = CUE_SCRIPT_UPDATE | CUE_SCRIPT_COLLISION | CUE_SCRIPT_ANIMATION | CUE_SCRIPT_EFFECT;
    };
    struct Binding final
    {
        EntityHandle entity;
        bool isActive;
        std::shared_ptr<const std::vector<ScriptDescriptor>> scripts;
    };

    /// @brief 元の C# の履歴に、実行中の Object と同一型の複数割当を区別する情報を付ける
    [[nodiscard]] Result<void> checked_callback(CueScriptStatus a_status) const
    {
        auto result = checked(a_status);
        auto *error = result.try_error();
        if (error && callbackWorld && callbackRecord && error->operation.find("\n  at ") != std::string::npos)
        {
            const auto &record = *callbackRecord;
            auto id = callbackWorld->object_id(record.entity);
            error->operation += "\n  Object=";
            error->operation += id.has_value() ? *id.try_value() : std::string_view{"<destroyed>"};
            error->operation += " Type=" + record.descriptor.typeId + " Instance=" + record.descriptor.instanceId;
        }
        return result;
    }

#if defined(CUE_PROFILE_ZONES)
    /// @brief 関数呼出中だけ Script 側の区間を借用する。再入時は実際の割当の Token で照合する
    static void CUE_SCRIPT_CALL profile(void *a_context, CueScriptProfileZone *a_zone, std::uint32_t a_begin) noexcept
    {
        auto *state = static_cast<State *>(a_context);
        if (!state || !a_zone || !state->callbackRecord)
        {
            return;
        }
        const auto *record = state->callbackRecord;
        if (a_begin && a_zone->instance != record->token)
        {
            const auto found = std::ranges::find(state->records, a_zone->instance, &Record::token);
            if (found == state->records.end())
            {
                return;
            }
            record = &*found;
        }
        profile_script_zone(*a_zone, a_begin != 0, record->descriptor.instanceId);
    }
#endif
    struct Desired final
    {
        EntityHandle entity;
        ScriptDescriptor descriptor;
        bool isActive;
        // reconcile 中は逆順の生存順位、確定後は同一 Tick の Record だけを借用する
        std::size_t reverseRank = 0;
        Record *record = nullptr;
        bool needsEnable = false;
    };
    /// @brief 同じ Scene Instance に属する Script の Asset 参照を、Entity の寿命と分けて保持する
    struct SceneAssetRequests final
    {
        SceneInstanceHandle scene;
        std::unordered_map<std::uint64_t, ResourceRequest> references;
    };

    // Module は最初に宣言し、全 Token と Callback の保持値より後に破棄する
    std::unique_ptr<RuntimeGameModule> module;
    JobSystem *bindingJobs = nullptr;
    // DLL の Token は従来どおり ScriptSystem が所有する。Engine 側の配列だけを用途別に集計する
    std::pmr::vector<Record> records{cpu_memory_resource(CpuMemoryUse::Script)};
    std::pmr::vector<Binding> bindings{cpu_memory_resource(CpuMemoryUse::Script)};
    // records の確保・削除は再構築中だけ。ここでは実体を所有せず Scene の割当順で借用する
    std::pmr::vector<const Record *> schedule{cpu_memory_resource(CpuMemoryUse::Script)};
    std::uint32_t scheduledCallbacks = 0;
    std::uint64_t scheduleBuilds = 0;
    std::uint64_t lastLateTick = 0;
    std::optional<bool> previousFocus;
    bool needsSchedule = true;
    scriptDiagnosticCallback reportCallback;
    ScriptSceneServices sceneServices;
    ScriptAudioServices audioServices;
    // 所有 Thread の判定は、別 Thread から更新中の callbackWorld を読む前に行う
    const std::thread::id ownerThread = std::this_thread::get_id();
    std::unique_ptr<IScriptSaveStorage> saves;
    ScriptDisplayState *display = nullptr;
    ScriptPhysicsServices physicsServices;
    World *world = nullptr;
    World *callbackWorld = nullptr;
    // 候補の作成・破棄中は検索と参照だけを許し、稼働中の World への書き込みを遮断する
    const State *restoringFrom = nullptr;
    bool blockedReloadCall = false;
    const Record *callbackRecord = nullptr;
    bool isRunning = false;
    bool isBusy = false;
    bool isUpdateCallback = false;
    bool didChangeEntities = false;
    CueScriptEngineApi engine{};
    ResourceManager *assets = nullptr;
    std::list<SceneAssetRequests> assetScopes;
    std::uint64_t nextAssetRequest = 1;
    GameInputFrame input;
    InputActionMap inputActions;
    InputActionMap defaultInputActions;
    bool sceneUiConsumedLeft = false;
    bool isLeftHeldByUi = false;
    std::vector<GameUiWidget> gameUi;
    std::vector<GameUiShape> gameUiShapes;
    std::size_t gameUiCapacity = k_maxGameUiWidgets;
    std::size_t skippedGameUi = 0;
    std::array<CueScriptInstance, k_maxGameUiWidgets> gameUiOwners{};
    std::array<bool, k_maxGameUiWidgets> warnedGameUiLineBreak{};
    std::optional<GameUiWidget> pressedGameUi;
    CueScriptInstance pressedGameUiOwner = 0;
    std::size_t pressedGameUiIndex = 0;
    CueScriptUpdateContext lastUpdate{};
    double animationTimeSeconds = 0.0;

    /// @brief 描画と同じ登録順で最前面の要素を探す
    [[nodiscard]] auto game_ui_at(float a_x, float a_y) noexcept
    {
        return std::ranges::find_if(gameUi, [=](const GameUiWidget &a_widget)
        {
            return hit_game_ui_button(a_widget, a_x, a_y);
        });
    }

    /// @brief 直近の確定配置から、押下位置を覆う要素とその Script を選ぶ
    void begin_game_ui()
    {
        skippedGameUi = 0;
        pressedGameUi.reset();
        const bool wasHeldByUi = isLeftHeldByUi && input.isCaptured && !input.didReset;
        const bool pressed = input.was_pressed(GameMouseButton::Left);
        if (!sceneUiConsumedLeft && input.isCaptured && !input.didReset && pressed && input.hasPointerPress)
        {
            const auto hit = game_ui_at(input.pointerPressX, input.pointerPressY);
            if (hit != gameUi.end() && hit->kind == GameUiKind::Button)
            {
                pressedGameUiIndex = static_cast<std::size_t>(std::distance(gameUi.begin(), hit));
                pressedGameUiOwner = gameUiOwners[pressedGameUiIndex];
                pressedGameUi.emplace(std::move(*hit));
            }
        }
        // 全 Script の実行前にゲーム用の入力を確定し、UI 上で始まった操作は解放まで消費する
        // 押下位置は即時 UI の再提出時に、重なりと所有 Script を照合するために残す
        const bool consumed = sceneUiConsumedLeft || pressedGameUi || (wasHeldByUi && !pressed);
        isLeftHeldByUi = consumed && input.is_down(GameMouseButton::Left);
        auto &left = input.buttons[static_cast<std::size_t>(GameMouseButton::Left)];
        if (consumed)
        {
            left = 0;
            input.hasPointerPress = false;
        }
        else if (wasHeldByUi && pressed && input.is_down(GameMouseButton::Left))
        {
            // UI を離して同じ Tick にゲームを押した場合、前の解放だけを除く
            left = k_inputDown | k_inputPressed;
        }
        std::ranges::fill(std::span(warnedGameUiLineBreak).subspan(gameUi.size()), false);
        gameUi.clear();
        gameUiShapes.clear();
    }

    /// @brief Game Callback の間だけ World API を有効にし、例外の経路でも借用を解除する
    class CallbackScope final
    {
      public:
        /// @brief 呼出し対象の World を一時的に借用する
        CallbackScope(State &a_state, World &a_world, const Record &a_record, bool a_isUpdate = false) noexcept
            : m_state(a_state)
        {
            m_state.callbackWorld = &a_world;
            m_state.callbackRecord = &a_record;
            m_state.isUpdateCallback = a_isUpdate;
        }
        /// @brief Callback の外では Engine API の利用を拒否する
        ~CallbackScope()
        {
            m_state.callbackWorld = nullptr;
            m_state.callbackRecord = nullptr;
            m_state.isUpdateCallback = false;
        }

      private:
        State &m_state;
    };

    /// @brief 失効した Context と誤 Thread を ABI の入口で検証する
    static World *callback_world(void *a_context, bool a_readOnly = false) noexcept
    {
        auto *state = static_cast<State *>(a_context);
        if (!state || !state->callbackWorld)
        {
            return nullptr;
        }
        if (state->restoringFrom && !a_readOnly)
        {
            state->blockedReloadCall = true;
            return nullptr;
        }
        return state->callbackWorld;
    }

    /// @brief 旧 ABI の既存二種の表を照会する。書込先の行構造を拡張しない
    static CueScriptStatus CUE_SCRIPT_CALL read_table_row(void *a_context, CueScriptString a_id, std::uint32_t a_kind,
                                                          CueScriptString a_rowId, CueScriptTableRow *a_row) noexcept
    {
        if (!a_row || (a_kind != CUE_SCRIPT_TABLE_ITEMS && a_kind != CUE_SCRIPT_TABLE_ITEM_NAMES))
        {
            return status(1, "Script.table_kind");
        }
        CueScriptTableRowV2 row{};
        const auto result = read_table_row_v2(a_context, a_id, a_kind, a_rowId, &row);
        *a_row = {row.text, row.attack, row.price, row.found};
        return result;
    }

    /// @brief Game Session の読込済みテーブルを照会し、行の文字列を現在の ABI 呼出へ借用する
    static CueScriptStatus CUE_SCRIPT_CALL read_table_row_v2(void *a_context, CueScriptString a_id,
        std::uint32_t a_kind, CueScriptString a_rowId, CueScriptTableRowV2 *a_row) noexcept
    {
        try
        {
            if (!callback_world(a_context) || !a_id.data || a_id.size == 0 ||
                a_id.size > k_maxScriptPropertyTextBytes || (a_rowId.size != 0 && !a_rowId.data) || !a_row)
            {
                return status(1, "Script.table_context");
            }
            const auto &state = *static_cast<State *>(a_context);
            if (!state.assets)
            {
                return status(1, "Script.table_unavailable");
            }
            DataTableKind kind;
            switch (a_kind)
            {
            case CUE_SCRIPT_TABLE_ITEMS:
                kind = DataTableKind::Items;
                break;
            case CUE_SCRIPT_TABLE_ITEM_NAMES:
                kind = DataTableKind::ItemNames;
                break;
            case CUE_SCRIPT_TABLE_ENEMIES:
                kind = DataTableKind::Enemies;
                break;
            default:
                return status(1, "Script.table_kind");
            }
            const auto *table = state.assets->find_table({a_id.data, a_id.size});
            if (!table)
            {
                return status(1, "Script.table_missing");
            }
            if (table->kind != kind)
            {
                return status(1, "Script.table_kind");
            }
            *a_row = {};
            if (a_rowId.size != 0)
            {
                if (const auto *row = table->find({a_rowId.data, a_rowId.size}))
                {
                    *a_row = {text(row->text), text(row->en), row->attack, row->price, row->hp, row->attackIntervalMs, 1};
                }
            }
            return {};
        }
        catch (...)
        {
            return status(3, "Script.table_exception");
        }
    }

    /// @brief 削除を予約した Entity からも、その Callback の元の Scene に属する要求だけを回収する
    [[nodiscard]] std::optional<SceneInstanceHandle> releasing_scene(CueScriptEntity a_entity) const noexcept
    {
        return callbackRecord && callbackRecord->entity == entity(a_entity) ? callbackRecord->scene : std::nullopt;
    }
    /// @brief Callback の間だけ、全 Script に共通な入力を ABI の固定幅値で返す
    static CueScriptStatus CUE_SCRIPT_CALL read_input(void *a_context, CueScriptInput *a_output) noexcept
    {
        if (!callback_world(a_context) || !a_output)
        {
            return status(1, "Script.callback_context");
        }
        const auto &state = *static_cast<State *>(a_context);
        *a_output = {};
        if (!state.isUpdateCallback)
        {
            return status(0);
        }
        const auto &input = state.input;
        std::ranges::copy(input.keys, a_output->keys);
        std::ranges::copy(input.buttons, a_output->buttons);
        a_output->mouseDeltaX = input.mouseDeltaX;
        a_output->mouseDeltaY = input.mouseDeltaY;
        a_output->wheelX = input.wheelX;
        a_output->wheelY = input.wheelY;
        a_output->isCaptured = input.isCaptured ? 1u : 0u;
        return status(0);
    }
    /// @brief Game View の外側やフォーカス喪失時は無効値を返し、古い座標を再利用しない
    static CueScriptStatus CUE_SCRIPT_CALL read_pointer(void *a_context, CueScriptPointer *a_output) noexcept
    {
        if (!callback_world(a_context) || !a_output)
        {
            return status(1, "Script.pointer.arguments");
        }
        *a_output = {};
        const auto &state = *static_cast<State *>(a_context);
        const auto &input = state.input;
        if (state.isUpdateCallback)
        {
            a_output->didReset = input.didReset ? 1u : 0u;
            if (input.isCaptured && !input.didReset)
            {
                if (input.hasPointer)
                {
                    a_output->hasPointer = 1;
                    a_output->x = input.pointerX;
                    a_output->y = input.pointerY;
                }
                if (input.hasPointerPress && input.was_pressed(GameMouseButton::Left))
                {
                    a_output->hasPress = 1;
                    a_output->pressX = input.pointerPressX;
                    a_output->pressY = input.pointerPressY;
                }
            }
        }
        return status(0);
    }

    /// @brief v18 以降の Script へ入力 Frame 内の Controller だけを固定幅で返す
    static CueScriptStatus CUE_SCRIPT_CALL read_gamepads(void *a_context, CueScriptGamepadInput *a_output,
                                                        std::uint32_t a_capacity) noexcept
    {
        if (!callback_world(a_context) || !a_output || a_capacity != CUE_SCRIPT_GAMEPAD_CAPACITY)
        {
            return status(1, "Script.gamepad.arguments");
        }
        static_assert(k_gamepadCount == CUE_SCRIPT_GAMEPAD_CAPACITY);
        static_assert(k_gamepadButtonCount == CUE_SCRIPT_GAMEPAD_BUTTON_CAPACITY);
        static_assert(k_gamepadAxisCount == CUE_SCRIPT_GAMEPAD_AXIS_CAPACITY);
        const auto &state = *static_cast<State *>(a_context);
        for (std::size_t index = 0; index < k_gamepadCount; ++index)
        {
            auto &target = a_output[index];
            target = {};
            if (state.isUpdateCallback)
            {
                const auto &pad = state.input.gamepads[index];
                target.isConnected = pad.isConnected ? 1u : 0u;
                std::ranges::copy(pad.buttons, target.buttons);
                std::ranges::copy(pad.axes, target.axes);
            }
        }
        return status(0);
    }

    /// @brief Session の設定をその Callback の入力へ適用し、所有値だけを ABI から返す
    static CueScriptStatus CUE_SCRIPT_CALL read_input_action(void *a_context, CueScriptString a_name,
                                                            CueScriptInputAction *a_output) noexcept
    {
        try
        {
            if (!callback_world(a_context) || !a_name.data || a_name.size == 0 || a_name.size > 128 || !a_output)
            {
                return status(1, "Script.input_action.arguments");
            }
            auto &state = *static_cast<State *>(a_context);
            constexpr GameInputFrame k_noInput{};
            const auto &input = state.isUpdateCallback ? state.input : k_noInput;
            auto read = state.inputActions.read({a_name.data, a_name.size}, input);
            if (!read.has_value())
            {
                return status(*read.try_error());
            }
            const auto &action = *read.try_value();
            *a_output = {action.value.x, action.value.y,
                         (action.isDown ? k_inputDown : 0u) | (action.wasPressed ? k_inputPressed : 0u) |
                             (action.wasReleased ? k_inputReleased : 0u)};
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.input_action.exception");
        }
    }
    /// @brief 実行中の Slot だけを変更する。型タグと値を検証してから有限幅の列挙へ変換する
    static CueScriptStatus CUE_SCRIPT_CALL rebind_input_action(void *a_context, CueScriptString a_name,
                                                              std::uint32_t a_slot, std::uint32_t a_kind,
                                                              std::uint32_t a_code) noexcept
    {
        try
        {
            if (!callback_world(a_context) || !a_name.data || a_name.size == 0 || a_name.size > 128)
            {
                return status(1, "Script.input_action.arguments");
            }
            inputActionControl control;
            if (a_kind == CUE_SCRIPT_INPUT_CONTROL_KEY && a_code < static_cast<std::uint32_t>(GameKey::Count))
            {
                control = static_cast<GameKey>(a_code);
            }
            else if (a_kind == CUE_SCRIPT_INPUT_CONTROL_MOUSE_BUTTON &&
                     a_code < static_cast<std::uint32_t>(GameMouseButton::Count))
            {
                control = static_cast<GameMouseButton>(a_code);
            }
            else if (a_kind == CUE_SCRIPT_INPUT_CONTROL_MOUSE_AXIS &&
                     a_code < static_cast<std::uint32_t>(GameMouseAxis::Count))
            {
                control = static_cast<GameMouseAxis>(a_code);
            }
            else if (a_kind == CUE_SCRIPT_INPUT_CONTROL_GAMEPAD && (a_code >> 8) < k_gamepadCount &&
                     (a_code & 0xffu) < static_cast<std::uint32_t>(GamepadControlCode::Count))
            {
                control = GamepadBinding{static_cast<std::uint8_t>(a_code >> 8),
                                         static_cast<GamepadControlCode>(a_code & 0xffu)};
            }
            else
            {
                return status(1, "Script.input_action.control");
            }
            auto &state = *static_cast<State *>(a_context);
            auto rebound = state.inputActions.rebind({a_name.data, a_name.size}, a_slot, control);
            return rebound.has_value() ? status(0) : status(*rebound.try_error());
        }
        catch (...)
        {
            return status(3, "Script.input_action.exception");
        }
    }
    /// @brief 削除済み・世代変更済みの Scene だけの共有参照を Owner Thread で解放する
    [[nodiscard]] Result<void> release_dead_scene_assets(World &a_world)
    {
        auto scope = assetScopes.begin();
        while (scope != assetScopes.end())
        {
            const auto alive = a_world.is_alive(scope->scene);
            if (!alive.has_value())
            {
                return Result<void>::failure(*alive.try_error());
            }
            if (!*alive.try_value())
            {
                scope = assetScopes.erase(scope);
            }
            else
            {
                ++scope;
            }
        }
        return Result<void>::success();
    }
    /// @brief 通常要求を呼出し元 Scene に登録し、同じ ID の先読みを使用できるようにする
    static CueScriptStatus CUE_SCRIPT_CALL request_asset(void *a_context, CueScriptEntity a_entity,
                                                           CueScriptString a_id, std::uint32_t a_kind,
                                                           CueScriptAssetRequest *a_request) noexcept
    {
        return submit_asset(a_context, a_entity, a_id, a_kind, a_request, ResourceRequestPriority::Demand);
    }
    /// @brief Scene の終了時に解放する参照として、低優先度の先読みを登録する
    static CueScriptStatus CUE_SCRIPT_CALL prefetch_asset(void *a_context, CueScriptEntity a_entity,
                                                            CueScriptString a_id, std::uint32_t a_kind,
                                                            CueScriptAssetRequest *a_request) noexcept
    {
        return submit_asset(a_context, a_entity, a_id, a_kind, a_request, ResourceRequestPriority::Prefetch);
    }
    /// @brief ABI の種別と世代を確認し、Scene の参照 ID を公開する
    static CueScriptStatus submit_asset(void *a_context, CueScriptEntity a_entity, CueScriptString a_id,
                                         std::uint32_t a_kind, CueScriptAssetRequest *a_request,
                                         ResourceRequestPriority a_priority) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_request)
            {
                return status(1, "Script.callback_context");
            }
            auto &state = *static_cast<State *>(a_context);
            if (!state.assets)
            {
                return status(1, "Script.assets_unavailable");
            }
            if (!a_id.data || a_id.size == 0 || a_id.size > 256 || state.nextAssetRequest == 0)
            {
                return status(1, "Script.asset_request.arguments");
            }

            AssetKind kind;
            switch (a_kind)
            {
            case CUE_SCRIPT_ASSET_TEXTURE:
                kind = AssetKind::Texture;
                break;
            case CUE_SCRIPT_ASSET_MATERIAL:
                kind = AssetKind::Material;
                break;
            case CUE_SCRIPT_ASSET_MODEL:
                kind = AssetKind::Model;
                break;
            default:
                return status(1, "Script.asset_request.kind");
            }
            const auto scene = world->scene_instance(entity(a_entity));
            if (!scene.has_value())
            {
                return status(*scene.try_error());
            }
            const auto id = AssetId::parse({a_id.data, a_id.size}, kind);
            if (!id.has_value())
            {
                return status(*id.try_error());
            }
            auto request = state.assets->request(*id.try_value(), a_priority);
            if (!request.has_value())
            {
                return status(*request.try_error());
            }

            auto scope = std::ranges::find(state.assetScopes, *scene.try_value(), &SceneAssetRequests::scene);
            if (scope == state.assetScopes.end())
            {
                state.assetScopes.push_back({*scene.try_value(), {}});
                scope = std::prev(state.assetScopes.end());
            }
            const auto value = state.nextAssetRequest;
            scope->references.emplace(value, request.take_value());
            ++state.nextAssetRequest;
            *a_request = {scene.try_value()->world, value};
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.asset_request.exception");
        }
    }
    /// @brief Request を作った Scene と同じ世代からの操作だけを受け付ける
    [[nodiscard]] static Result<SceneAssetRequests *> asset_scope(void *a_context, CueScriptEntity a_entity,
                                                                  CueScriptAssetRequest a_request, bool a_releasing = false)
    {
        using scopeResult = Result<SceneAssetRequests *>;
        auto *world = callback_world(a_context, a_releasing);
        if (!world)
        {
            return scopeResult::failure({ErrorCategory::InvalidState, "Script.callback_context"});
        }
        auto &state = *static_cast<State *>(a_context);
        const auto current = world->scene_instance(entity(a_entity));
        const auto former = !current.has_value() && a_releasing ? state.releasing_scene(a_entity) : std::nullopt;
        if (!current.has_value() && !former)
        {
            return scopeResult::failure(*current.try_error());
        }
        const auto scene = former ? *former : *current.try_value();
        if (a_request.world != scene.world || a_request.value == 0)
        {
            return scopeResult::failure({ErrorCategory::InvalidArgument, "Script.asset_request.handle"});
        }
        auto &scopes = state.assetScopes;
        auto found = std::ranges::find(scopes, scene, &SceneAssetRequests::scene);
        if (found == scopes.end())
        {
            // Scene の破棄で参照を回収済みなら解放は完了している
            return former ? scopeResult::success(nullptr)
                          : scopeResult::failure({ErrorCategory::InvalidArgument, "Script.asset_request.handle"});
        }
        return scopeResult::success(&*found);
    }
    /// @brief 完了を待たず、CPU Asset の状態を ABI の固定幅値で返す
    static CueScriptStatus CUE_SCRIPT_CALL asset_status(void *a_context, CueScriptEntity a_entity,
                                                          CueScriptAssetRequest a_request, std::uint32_t *a_value) noexcept
    {
        try
        {
            if (!a_value)
            {
                return status(1, "Script.asset_status.output");
            }
            const auto scope = asset_scope(a_context, a_entity, a_request);
            if (!scope.has_value())
            {
                return status(*scope.try_error());
            }
            const auto &references = (*scope.try_value())->references;
            const auto found = references.find(a_request.value);
            if (found == references.end())
            {
                return status(1, "Script.asset_request.handle");
            }
            switch (found->second.status())
            {
            case ResourceRequestStatus::Loading:
                *a_value = CUE_SCRIPT_ASSET_LOADING;
                break;
            case ResourceRequestStatus::Ready:
                *a_value = CUE_SCRIPT_ASSET_READY;
                break;
            case ResourceRequestStatus::Failed:
                *a_value = CUE_SCRIPT_ASSET_FAILED;
                break;
            case ResourceRequestStatus::Cancelled:
                *a_value = CUE_SCRIPT_ASSET_CANCELLED;
                break;
            }
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.asset_status.exception");
        }
    }
    /// @brief 指定 Scene の参照だけを取り消すか破棄し、例外を ABI の外へ出さない
    static CueScriptStatus finish_asset(void *a_context, CueScriptEntity a_entity, CueScriptAssetRequest a_request,
                                        bool a_release) noexcept
    {
        try
        {
            const auto scope = asset_scope(a_context, a_entity, a_request, a_release);
            if (!scope.has_value())
            {
                return status(*scope.try_error());
            }
            if (!*scope.try_value())
            {
                return status(0);
            }
            auto &references = (*scope.try_value())->references;
            const auto found = references.find(a_request.value);
            if (found == references.end())
            {
                return status(1, "Script.asset_request.handle");
            }
            if (a_release)
            {
                references.erase(found);
            }
            else
            {
                found->second.cancel();
            }
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.asset_release.exception");
        }
    }
    /// @brief 参照 ID は維持し、読込結果の所有だけを取り消す
    static CueScriptStatus CUE_SCRIPT_CALL cancel_asset(void *a_context, CueScriptEntity a_entity,
                                                          CueScriptAssetRequest a_request) noexcept
    {
        return finish_asset(a_context, a_entity, a_request, false);
    }
    /// @brief 参照 ID と読込結果の所有を同時に手放す
    static CueScriptStatus CUE_SCRIPT_CALL release_asset(void *a_context, CueScriptEntity a_entity,
                                                           CueScriptAssetRequest a_request) noexcept
    {
        return finish_asset(a_context, a_entity, a_request, true);
    }
    /// @brief Scene の所有権と Texture の読込状態を照合し、対象 Mesh へ独立した参照を渡す
    static CueScriptStatus CUE_SCRIPT_CALL set_base_color_texture(void *a_context, CueScriptEntity a_owner,
                                                                    CueScriptEntity a_target,
                                                                    CueScriptAssetRequest a_request) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world)
            {
                return status(1, "Script.callback_context");
            }
            if (!static_cast<State *>(a_context)->assets)
            {
                return status(1, "Script.assets_unavailable");
            }
            const auto target = entity(a_target);
            const auto ownerScene = world->scene_instance(entity(a_owner));
            const auto targetScene = world->scene_instance(target);
            if (!ownerScene.has_value())
            {
                return status(*ownerScene.try_error());
            }
            if (!targetScene.has_value())
            {
                return status(*targetScene.try_error());
            }
            if (*ownerScene.try_value() != *targetScene.try_value())
            {
                return status(1, "Script.texture.target_scene");
            }
            auto mesh = world->get_component<MeshRendererComponent>(target);
            if (!mesh.has_value())
            {
                return status(*mesh.try_error());
            }

            if (a_request.world == 0 && a_request.value == 0)
            {
                (*mesh.try_value())->set_base_color_texture({});
                return status(0);
            }
            const auto scope = asset_scope(a_context, a_owner, a_request);
            if (!scope.has_value())
            {
                return status(*scope.try_error());
            }
            const auto &references = (*scope.try_value())->references;
            const auto found = references.find(a_request.value);
            if (found == references.end())
            {
                return status(1, "Script.asset_request.handle");
            }
            const auto loaded = found->second.poll();
            if (!loaded.has_value())
            {
                return status(*loaded.try_error());
            }
            if (!*loaded.try_value())
            {
                return status(1, "Script.texture.loading");
            }
            const auto *texture = std::get_if<std::shared_ptr<const TextureResource>>(&**loaded.try_value());
            if (!texture || !*texture)
            {
                return status(1, "Script.texture.kind");
            }
            (*mesh.try_value())->set_base_color_texture(*texture);
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.texture.exception");
        }
    }
    /// @brief 例外を DLL の外へ出さず、生存を世代付き Handle で検証する
    static CueScriptStatus CUE_SCRIPT_CALL is_alive(void *a_context, CueScriptEntity a_entity,
                                                    std::uint32_t *a_alive) noexcept
    {
        try
        {
            auto *world = callback_world(a_context, true);
            if (!world || !a_alive)
            {
                return status(1, "Script.callback_context");
            }
            auto result = world->is_alive(entity(a_entity));
            if (!result.has_value())
            {
                return status(*result.try_error());
            }
            *a_alive = *result.try_value() ? 1u : 0u;
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.is_alive.exception");
        }
    }
    /// @brief Component を呼出中だけ借用し、数学型の所有値を ABI へ複写する
    static CueScriptStatus CUE_SCRIPT_CALL get_transform(void *a_context, CueScriptEntity a_entity,
                                                         CueScriptTransform *a_value) noexcept
    {
        try
        {
            auto *world = callback_world(a_context, true);
            if (!world || !a_value)
            {
                return status(1, "Script.callback_context");
            }
            auto component = world->get_component<TransformComponent>(entity(a_entity));
            if (!component.has_value())
            {
                return status(*component.try_error());
            }
            const auto value = (*component.try_value())->local();
            *a_value = {{value.position.x, value.position.y, value.position.z},
                        {value.rotation.x, value.rotation.y, value.rotation.z, value.rotation.w},
                        {value.scale.x, value.scale.y, value.scale.z}};
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.get_transform.exception");
        }
    }

    /// @brief 投影設定を固定幅の値で返し、Camera の内部型を Module に公開しない
    static CueScriptStatus CUE_SCRIPT_CALL get_camera(void *a_context, CueScriptEntity a_entity,
                                                      CueScriptCamera *a_value) noexcept
    {
        try
        {
            auto *world = callback_world(a_context, true);
            if (!world || !a_value)
            {
                return status(1, "Script.callback_context");
            }
            auto component = world->get_component<CameraComponent>(entity(a_entity));
            if (!component.has_value())
            {
                return status(*component.try_error());
            }
            const auto &projection = (*component.try_value())->projection();
            *a_value = {projection.verticalFovRadians, projection.nearClip, projection.farClip};
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.get_camera.exception");
        }
    }

    /// @brief Asset ID の値だけを ABI Buffer へ複写する。切り詰めた ID は返さない
    static CueScriptStatus CUE_SCRIPT_CALL get_mesh_renderer(void *a_context, CueScriptEntity a_entity,
                                                             CueScriptMeshRenderer *a_value) noexcept
    {
        try
        {
            auto *world = callback_world(a_context, true);
            if (!world || !a_value)
            {
                return status(1, "Script.callback_context");
            }
            auto component = world->get_component<MeshRendererComponent>(entity(a_entity));
            if (!component.has_value())
            {
                return status(*component.try_error());
            }
            const auto id = (*component.try_value())->mesh_id();
            if (id.empty() || id.size() > sizeof(a_value->assetId))
            {
                return status(1, "Script.get_mesh_renderer.asset");
            }
            std::memcpy(a_value->assetId, id.data(), id.size());
            a_value->assetIdSize = static_cast<std::uint32_t>(id.size());
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.get_mesh_renderer.exception");
        }
    }

    /// @brief Entity から同じ World 内の Scene Instance を解決する
    static CueScriptStatus CUE_SCRIPT_CALL get_scene_instance(void *a_context, CueScriptEntity a_entity,
                                                               CueScriptSceneInstance *a_scene) noexcept
    {
        try
        {
            auto *world = callback_world(a_context, true);
            if (!world || !a_scene)
            {
                return status(1, "Script.callback_context");
            }
            auto result = world->scene_instance(entity(a_entity));
            if (!result.has_value())
            {
                return status(*result.try_error());
            }
            const auto &scene = *result.try_value();
            *a_scene = {scene.world, scene.index, scene.generation};
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.get_scene_instance.exception");
        }
    }

    /// @brief 現在有効で初期化済みの割当だけを照合し、Module 内の Token を返す
    static CueScriptStatus CUE_SCRIPT_CALL find_script(void *a_context, CueScriptEntity a_entity,
                                                        CueScriptString a_type, CueScriptString a_instance,
                                                        CueScriptInstance *a_token) noexcept
    {
        try
        {
            auto *world = callback_world(a_context, true);
            if (!world || !a_token || !a_type.data || !a_type.size || a_type.size > 128 ||
                (a_instance.size && (!a_instance.data || a_instance.size != 36)))
            {
                return status(1, "Script.lookup.arguments");
            }
            const auto handle = entity(a_entity);
            const auto active = world->is_active(handle);
            const auto component = world->get_component<ScriptComponent>(handle);
            if (!active.has_value() || !*active.try_value() || !component.has_value() ||
                !(*component.try_value())->is_active())
            {
                return status(1, "Script.lookup.inactive_or_missing");
            }
            const std::string_view type(a_type.data, a_type.size);
            const std::string_view id = a_instance.size ? std::string_view(a_instance.data, a_instance.size)
                                                        : std::string_view{};
            const ScriptDescriptor *match = nullptr;
            for (const auto &script : (*component.try_value())->scripts())
            {
                if (script.typeId == type && (id.empty() || script.instanceId == id))
                {
                    if (match)
                    {
                        return status(1, "Script.lookup.ambiguous");
                    }
                    match = &script;
                }
            }
            if (!match || !match->isEnabled)
            {
                return status(1, "Script.lookup.inactive_or_missing");
            }
            const auto &records = static_cast<State *>(a_context)->records;
            const auto found = std::find_if(records.begin(), records.end(), [&](const Record &a_record)
            {
                return a_record.entity == handle && a_record.descriptor.typeId == type &&
                       a_record.descriptor.instanceId == match->instanceId && a_record.isReady && !a_record.hasStopped;
            });
            if (found == records.end())
            {
                return status(1, "Script.lookup.not_ready");
            }
            *a_token = found->token;
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.lookup.exception");
        }
    }
    /// @brief Math の検証を通して Transform を変更し、次の World 同期で行列を確定する
    static CueScriptStatus CUE_SCRIPT_CALL set_transform(void *a_context, CueScriptEntity a_entity,
                                                         const CueScriptTransform *a_value) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_value)
            {
                return status(1, "Script.callback_context");
            }
            auto component = world->get_component<TransformComponent>(entity(a_entity));
            if (!component.has_value())
            {
                return status(*component.try_error());
            }
            auto result = (*component.try_value())
                              ->set_local({{a_value->position[0], a_value->position[1], a_value->position[2]},
                                           {a_value->rotation[0], a_value->rotation[1], a_value->rotation[2],
                                            a_value->rotation[3]},
                                           {a_value->scale[0], a_value->scale[1], a_value->scale[2]}});
            return result.has_value() ? status(0) : status(*result.try_error());
        }
        catch (...)
        {
            return status(3, "Script.set_transform.exception");
        }
    }

    /// @brief 現在の Local 値に変更を適用し、全成分の検証に成功してから ECS へ反映する
    static CueScriptStatus CUE_SCRIPT_CALL change_transform(void *a_context, CueScriptEntity a_entity,
                                                           const CueScriptTransformChange *a_change) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_change)
            {
                return status(1, "Script.change_transform.context");
            }
            constexpr float math::float3::*k_axes[]{&math::float3::x, &math::float3::y, &math::float3::z};
            if (a_change->field > CUE_SCRIPT_TRANSFORM_SCALE || a_change->axis >= std::size(k_axes) ||
                a_change->operation > CUE_SCRIPT_TRANSFORM_TRANSLATE ||
                (a_change->operation == CUE_SCRIPT_TRANSFORM_TRANSLATE && a_change->field != CUE_SCRIPT_TRANSFORM_POSITION))
            {
                return status(1, "Script.change_transform.arguments");
            }
            auto found = world->get_component<TransformComponent>(entity(a_entity));
            if (!found.has_value())
            {
                return status(*found.try_error());
            }
            auto &component = **found.try_value();
            auto next = component.local();
            if (a_change->operation == CUE_SCRIPT_TRANSFORM_TRANSLATE)
            {
                const auto &offset = a_change->value;
                next.position = next.position + math::float3{offset[0], offset[1], offset[2]};
            }
            else
            {
                auto &vector = a_change->field == CUE_SCRIPT_TRANSFORM_POSITION ? next.position : next.scale;
                auto &axis = vector.*k_axes[a_change->axis];
                const float value = a_change->value[0];
                switch (a_change->operation)
                {
                case CUE_SCRIPT_TRANSFORM_SET:
                    axis = value;
                    break;
                case CUE_SCRIPT_TRANSFORM_ADD:
                    axis += value;
                    break;
                case CUE_SCRIPT_TRANSFORM_MULTIPLY:
                    axis *= value;
                    break;
                }
            }
            auto applied = component.set_local(next);
            return applied.has_value() ? status(0) : status(*applied.try_error());
        }
        catch (...)
        {
            return status(3, "Script.change_transform.exception");
        }
    }
    /// @brief SceneInstance を明示して同名 Object の別 Instance 混同を防ぐ
    static CueScriptStatus CUE_SCRIPT_CALL find_by_name(void *a_context, CueScriptSceneInstance a_instance,
                                                        CueScriptString a_name, CueScriptEntity *a_entity) noexcept
    {
        try
        {
            auto *world = callback_world(a_context, true);
            if (!world || !a_entity || !a_name.data || a_name.size == 0 || a_name.size > 1024)
            {
                return status(1, "Script.find.arguments");
            }
            auto found = world->find_by_name({a_instance.world, a_instance.index, a_instance.generation},
                                             std::string_view(a_name.data, a_name.size));
            if (!found.has_value())
            {
                return status(*found.try_error());
            }
            *a_entity = entity(*found.try_value());
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.find.exception");
        }
    }
    /// @brief 例外を ABI 内で止め、Scope 外の World 操作を拒否する
    template <bool ReadOnly = false, typename Callback>
    static CueScriptStatus world_call(void *a_context, Callback a_callback) noexcept
    {
        try
        {
            auto *world = callback_world(a_context, ReadOnly);
            if (!world)
            {
                return status(1, "Script.callback_context");
            }
            auto result = a_callback(*world, *static_cast<State *>(a_context));
            return result.has_value() ? status(0) : status(*result.try_error());
        }
        catch (...)
        {
            return status(3, "Script.world_api.exception");
        }
    }

    /// @brief Scene 内の永続 ID を世代付き Entity に変換する
    static CueScriptStatus CUE_SCRIPT_CALL find_by_id(void *a_context, CueScriptSceneInstance a_scene,
                                                     CueScriptString a_id, CueScriptEntity *a_output) noexcept
    {
        return world_call<true>(a_context, [&](World &a_world, State &) -> Result<void>
        {
            if (!a_output || !a_id.data || a_id.size == 0 || a_id.size > 1024)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.find_by_id.arguments"});
            }
            auto found = a_world.find_by_id({a_scene.world, a_scene.index, a_scene.generation},
                                            std::string_view(a_id.data, a_id.size));
            if (!found.has_value())
            {
                return Result<void>::failure(*found.try_error());
            }
            *a_output = entity(*found.try_value());
            return Result<void>::success();
        });
    }

    /// @brief World に Camera の明示選択を渡す。空値は解除として扱う
    static CueScriptStatus CUE_SCRIPT_CALL set_main_camera(void *a_context, CueScriptEntity a_camera) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) { return a_world.set_main_camera(entity(a_camera)); });
    }

    /// @brief 遷移の時間管理と割り込みは World に集約し、Script の生存期間から独立させる
    static CueScriptStatus CUE_SCRIPT_CALL blend_main_camera(void *a_context, CueScriptEntity a_camera,
                                                             double a_blendSeconds) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &)
                          { return a_world.set_main_camera(entity(a_camera), a_blendSeconds); });
    }

    /// @brief 呼び出し元の出力領域を確認した後で World に再生を依頼する
    static CueScriptStatus CUE_SCRIPT_CALL play_camera_shake(void *a_context, const CueScriptCameraShake *a_settings,
                                                            std::int32_t *a_output) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) -> Result<void>
        {
            if (!a_settings || !a_output)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.camera_shake.arguments"});
            }
            const auto &offset = a_settings->translation;
            const auto &angles = a_settings->rotationDegrees;
            auto play = a_world.play_camera_shake({{offset[0], offset[1], offset[2]}, {angles[0], angles[1], angles[2]},
                                                  a_settings->frequencyHz, a_settings->durationSeconds, a_settings->decay});
            if (!play.has_value())
            {
                return Result<void>::failure(*play.try_error());
            }
            *a_output = play.take_value();
            return Result<void>::success();
        });
    }

    /// @brief ID の借用は呼び出し中のみ。未選択時の ID 0 と全停止を区別する
    static CueScriptStatus CUE_SCRIPT_CALL stop_camera_shake(void *a_context, const std::int32_t *a_id) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &)
        {
            return a_id ? a_world.stop_camera_shake(*a_id) : a_world.stop_camera_shake();
        });
    }

    /// @brief 現在の選択だけを返し、未選択のときに別の Camera を探索しない
    static CueScriptStatus CUE_SCRIPT_CALL get_main_camera(void *a_context, CueScriptEntity *a_output) noexcept
    {
        return world_call<true>(a_context, [&](World &a_world, State &) -> Result<void>
        {
            if (!a_output)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.main_camera.output"});
            }
            auto camera = a_world.main_camera();
            if (!camera.has_value())
            {
                return Result<void>::failure(*camera.try_error());
            }
            *a_output = entity(camera.try_value()->value_or(EntityHandle{}));
            return Result<void>::success();
        });
    }

    /// @brief Host が提供したゲーム画面だけを使用する。表示面がない場合も未選択カメラと同様に扱う
    template <typename Output, typename Convert>
    static CueScriptStatus read_camera_screen(void *a_context, Output *a_output, Convert a_convert) noexcept
    {
        if (!a_output)
        {
            return status(1, "Script.camera_screen.output");
        }
        return world_call<true>(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_state.display || a_state.display->cameraAspect <= 0)
            {
                *a_output = {};
                return Result<void>::success();
            }
            auto screen = CameraScreen::from_main_camera(a_world, a_state.display->cameraAspect);
            if (!screen.has_value())
            {
                return Result<void>::failure(*screen.try_error());
            }
            *a_output = a_convert(*screen.try_value());
            return Result<void>::success();
        });
    }

    /// @brief 正規化済みの入力をそのまま受け取り、World 空間のレイを値で渡す
    static CueScriptStatus CUE_SCRIPT_CALL screen_point_to_ray(void *a_context, float a_x, float a_y,
                                                               CueScriptCameraRay *a_output) noexcept
    {
        return read_camera_screen(a_context, a_output, [&](const CameraScreen &a_screen)
        {
            const auto [p, d, valid] = a_screen.screen_point_to_ray({a_x, a_y});
            return CueScriptCameraRay{{p.x, p.y, p.z}, {d.x, d.y, d.z}, valid ? 1u : 0u};
        });
    }

    /// @brief 画面外の位置とカメラ背後を区別できるよう、前方距離と有効性も返す
    static CueScriptStatus CUE_SCRIPT_CALL world_to_screen_point(void *a_context, float a_x, float a_y, float a_z,
                                                                 CueScriptScreenPoint *a_output) noexcept
    {
        return read_camera_screen(a_context, a_output, [&](const CameraScreen &a_screen)
        {
            const auto [p, depth, valid, inside] = a_screen.world_to_screen_point({a_x, a_y, a_z});
            return CueScriptScreenPoint{{p.x, p.y}, depth, valid ? 1u : 0u, inside ? 1u : 0u};
        });
    }

    /// @brief 候補の投影設定を Component に検証させる
    static CueScriptStatus CUE_SCRIPT_CALL set_camera(void *a_context, CueScriptEntity a_target,
                                                     const CueScriptCamera *a_camera) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) -> Result<void>
        {
            if (!a_camera)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.camera.arguments"});
            }
            auto component = a_world.get_component<CameraComponent>(entity(a_target));
            if (!component.has_value())
            {
                return Result<void>::failure(*component.try_error());
            }
            return (*component.try_value())->set_projection(
                {a_camera->verticalFovRadians, a_camera->nearClip, a_camera->farClip});
        });
    }

    /// @brief Entity の有効状態を切り替える。Component や設定を破棄しない
    static CueScriptStatus CUE_SCRIPT_CALL set_active(void *a_context, CueScriptEntity a_target,
                                                     std::uint32_t a_active) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state)
        {
            auto result = a_world.set_active(entity(a_target), a_active != 0);
            a_state.didChangeEntities = a_state.didChangeEntities || result.has_value();
            return result;
        });
    }

    /// @brief 所有する World から現時点の Entity 自身の有効状態を取得する
    static CueScriptStatus CUE_SCRIPT_CALL get_active(void *a_context, CueScriptEntity a_target,
                                                     std::uint32_t *a_active) noexcept
    {
        return world_call<true>(a_context, [&](World &a_world, State &) -> Result<void>
        {
            if (!a_active)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.get_active.arguments"});
            }
            auto active = a_world.is_active(entity(a_target));
            if (const auto *error = active.try_error())
            {
                return Result<void>::failure(*error);
            }
            *a_active = active.take_value() ? 1u : 0u;
            return Result<void>::success();
        });
    }

    /// @brief 呼出元の所属 Scene に Transform 付き Entity を予約し、文字列の借用を ABI 内で終える
    static CueScriptStatus CUE_SCRIPT_CALL create_object(void *a_context, CueScriptEntity a_owner,
                                                         CueScriptString a_id, CueScriptString a_name) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) -> Result<void>
        {
            auto scene = a_world.scene_instance(entity(a_owner));
            if (!scene.has_value())
            {
                return Result<void>::failure(*scene.try_error());
            }
            if (!a_id.data || !a_id.size || a_id.size > 1024 || !a_name.data || !a_name.size || a_name.size > 1024)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.create_object.arguments"});
            }
            std::string id(a_id.data, a_id.size);
            std::string name(a_name.data, a_name.size);
            if (!is_valid_utf8_text(name) || std::any_of(name.begin(), name.end(),
                [](unsigned char a_byte) { return a_byte < 0x20 || a_byte == 0x7f; }))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.create_object.name"});
            }
            auto existing = a_world.find_by_id(*scene.try_value(), id);
            if (existing.has_value() || existing.try_error()->operation != "World.find.not_found")
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.create_object.id"});
            }
            // 同じ境界で競合した ID は最初の予約を残す。Scene の破棄後に別世代へ生成しない
            return a_world.defer([instance = scene.take_value(), id = std::move(id), name = std::move(name)]
                                 (World &a_target) -> Result<void>
            {
                auto alive = a_target.is_alive(instance);
                if (!alive.has_value())
                {
                    return Result<void>::failure(*alive.try_error());
                }
                if (!*alive.try_value() || a_target.find_by_id(instance, id).has_value())
                {
                    return Result<void>::success();
                }
                auto created = a_target.create_entity(instance, id, name);
                if (!created.has_value())
                {
                    return Result<void>::failure(*created.try_error());
                }
                auto transform = a_target.add_component<TransformComponent>(*created.try_value());
                return transform.has_value() ? Result<void>::success() : Result<void>::failure(*transform.try_error());
            });
        });
    }

    /// @brief 対象の世代を予約時と確定時の両方で検証し、削除済み Entity を変更しない
    static CueScriptStatus CUE_SCRIPT_CALL change_component(void *a_context, CueScriptEntity a_target,
                                                            std::uint32_t a_kind, std::uint32_t a_add) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) -> Result<void>
        {
            const auto target = entity(a_target);
            auto alive = a_world.is_alive(target);
            if (!alive.has_value())
            {
                return Result<void>::failure(*alive.try_error());
            }
            if (!*alive.try_value() || a_add > 1)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.change_component.arguments"});
            }
            WorldCommandBuffer commands;
            const auto record = [&]<typename T>() -> Result<void>
            {
                auto queued = a_add ? commands.add_component<T>(target) : commands.remove_component<T>(target);
                return queued.has_value() ? a_world.defer_commands(commands) : std::move(queued);
            };
            switch (a_kind)
            {
            case CUE_SCRIPT_COMPONENT_TRANSFORM:
                return record.template operator()<TransformComponent>();
            case CUE_SCRIPT_COMPONENT_CAMERA:
                return record.template operator()<CameraComponent>();
            case CUE_SCRIPT_COMPONENT_MESH_RENDERER:
                return record.template operator()<MeshRendererComponent>();
            default:
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.change_component.kind"});
            }
        });
    }

    /// @brief 対象を検索対象から外し、World の構造変更境界で回収する
    static CueScriptStatus CUE_SCRIPT_CALL destroy_entity(void *a_context, CueScriptEntity a_target) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state)
        {
            auto result = a_world.destroy_entity(entity(a_target));
            a_state.didChangeEntities = a_state.didChangeEntities || result.has_value();
            return result;
        });
    }

    /// @brief Scene をまたがない親変更を World へ予約する
    static CueScriptStatus CUE_SCRIPT_CALL set_parent(void *a_context, CueScriptEntity a_target,
                                                      CueScriptEntity a_parent) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &)
        { return a_world.set_parent(entity(a_target), entity(a_parent)); });
    }

    /// @brief 構造確定済みの親を値で返す
    static CueScriptStatus CUE_SCRIPT_CALL get_parent(void *a_context, CueScriptEntity a_target,
                                                      CueScriptEntity *a_output) noexcept
    {
        return world_call<true>(a_context, [&](World &a_world, State &) -> Result<void>
        {
            if (!a_output)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.parent.output"});
            }
            auto parent = a_world.parent(entity(a_target));
            if (!parent.has_value())
            {
                return Result<void>::failure(*parent.try_error());
            }
            *a_output = entity(parent.try_value()->value_or(EntityHandle{}));
            return Result<void>::success();
        });
    }

    /// @brief 最後に同期した行列を値に分解する。Shear を持つ行列は TRS として返さない
    static CueScriptStatus CUE_SCRIPT_CALL get_world_transform(void *a_context, CueScriptEntity a_target,
                                                              CueScriptTransform *a_output) noexcept
    {
        return world_call<true>(a_context, [&](World &a_world, State &) -> Result<void>
        {
            if (!a_output)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.world_transform.output"});
            }
            auto component = a_world.get_component<const TransformComponent>(entity(a_target));
            if (!component.has_value())
            {
                return Result<void>::failure(*component.try_error());
            }
            auto decomposed = math::decompose_transform((*component.try_value())->world_matrix());
            if (!decomposed.has_value())
            {
                return Result<void>::failure(*decomposed.try_error());
            }
            const auto &value = *decomposed.try_value();
            *a_output = {{value.position.x, value.position.y, value.position.z},
                         {value.rotation.x, value.rotation.y, value.rotation.z, value.rotation.w},
                         {value.scale.x, value.scale.y, value.scale.z}};
            return Result<void>::success();
        });
    }

    /// @brief 呼び出すたびに世代付き Entity を解決し、同じ Prefab の別配置や再読込済みの経路を区別する
    template <typename Callback>
    static CueScriptStatus read_spline(void *a_context, CueScriptEntity a_target, Callback a_callback) noexcept
    {
        return world_call<true>(a_context, [&](World &a_world, State &) -> Result<void>
        {
            const auto id = entity(a_target);
            auto spline = a_world.get_component<const SplineComponent>(id);
            if (!spline.has_value())
            {
                return Result<void>::failure(*spline.try_error());
            }
            auto transform = a_world.get_component<const TransformComponent>(id);
            if (!transform.has_value())
            {
                return Result<void>::failure(*transform.try_error());
            }
            // TRS に分解せず、親の非均一 Scale によるせん断も含む同期済み行列で評価する
            return a_callback(*spline.take_value(), transform.take_value());
        });
    }

    /// @brief 現在の配置に対する全長と閉路設定を返す
    static CueScriptStatus CUE_SCRIPT_CALL get_spline(void *a_context, CueScriptEntity a_target,
                                                       CueScriptSpline *a_output) noexcept
    {
        if (!a_output)
        {
            return status(1, "Script.spline.output");
        }
        return read_spline(a_context, a_target, [&](const SplineComponent &a_spline,
                                                     const TransformComponent *a_transform)
        {
            auto length = a_spline.length(a_transform);
            if (!length.has_value())
            {
                return Result<void>::failure(*length.try_error());
            }
            *a_output = {length.take_value(), a_spline.is_closed() ? 1u : 0u};
            return Result<void>::success();
        });
    }

    /// @brief 距離の検証、端点制限と周回を Runtime の距離評価に統一する
    static CueScriptStatus CUE_SCRIPT_CALL sample_spline(void *a_context, CueScriptEntity a_target, double a_distance,
                                                          CueScriptSplineSample *a_output) noexcept
    {
        if (!a_output)
        {
            return status(1, "Script.spline.output");
        }
        return read_spline(a_context, a_target, [&](const SplineComponent &a_spline,
                                                     const TransformComponent *a_transform)
        {
            auto sample = a_spline.evaluate_distance(a_distance, a_transform);
            if (!sample.has_value())
            {
                return Result<void>::failure(*sample.try_error());
            }
            const auto [p, t] = sample.take_value();
            *a_output = {{p.x, p.y, p.z}, {t.x, t.y, t.z}};
            return Result<void>::success();
        });
    }

    /// @brief 名前が指定された場合だけ、同じ時間範囲でのマーカー通過回数を数える
    static CueScriptStatus CUE_SCRIPT_CALL travel_spline(void *a_context, CueScriptEntity a_target, double a_from,
                                                         double a_to, CueScriptString a_marker,
                                                         CueScriptSplineTravel *a_output) noexcept
    {
        if (!a_output || (a_marker.size && !a_marker.data))
        {
            return status(1, "Script.spline.arguments");
        }
        return read_spline(a_context, a_target, [&](const SplineComponent &a_spline,
                                                     const TransformComponent *a_transform)
        {
            auto travel = a_spline.travel(a_from, a_to, a_transform);
            if (!travel.has_value())
            {
                return Result<void>::failure(*travel.try_error());
            }
            const auto value = travel.take_value();
            std::uint64_t crossings = 0;
            if (a_marker.size)
            {
                const auto &markers = a_spline.motion().markers;
                const std::string_view name(a_marker.data, a_marker.size);
                const auto marker = std::ranges::find(markers, name, &SplineMarker::name);
                if (marker == markers.end())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.spline.marker"});
                }
                crossings = value.crossings(marker->distance);
            }
            const auto &[p, t] = value.sample;
            *a_output = {{{p.x, p.y, p.z}, {t.x, t.y, t.z}}, value.startDistance, value.distance, value.length,
                         value.duration, value.loops, crossings, value.isFinished ? 1u : 0u,
                         a_spline.motion().loop ? 1u : 0u};
            return Result<void>::success();
        });
    }

    /// @brief 対象の Slot と有効な定数を照合し、共有 Material を変更せずに値を渡す
    static CueScriptStatus CUE_SCRIPT_CALL set_material_parameter(void *a_context, CueScriptEntity a_target,
                                                                  std::int32_t a_slot, CueScriptString a_name,
                                                                  const float *a_values, std::uint32_t a_width) noexcept
    {
        return world_call(
            a_context,
            [&](World &a_world, State &a_state) -> Result<void>
            {
                using R = Result<void>;
                if (!a_name.data || !a_name.size || a_name.size > k_maxMaterialNameBytes || a_width > 4 ||
                    (a_width == 0) != (a_values == nullptr))
                {
                    return R::failure({ErrorCategory::InvalidArgument, "MaterialParameter.arguments"});
                }
                auto mesh = a_world.get_component<MeshRendererComponent>(entity(a_target));
                auto component = a_world.find_component<MaterialComponent>(entity(a_target));
                if (!mesh.has_value() || !component.has_value())
                {
                    return R::failure(!mesh.has_value() ? *mesh.try_error() : *component.try_error());
                }

                // 公開されている Model の番号を安定した Slot ID へ解決する。Cube と旧 Model は単一 Slot
                auto &renderer = **mesh.try_value();
                const auto &services = a_state.sceneServices;
                const bool builtin = is_builtin_mesh_id(renderer.mesh_id());
                const auto *model =
                    !builtin && services.modelDefinition ? services.modelDefinition(renderer.mesh_id()) : nullptr;
                const bool single = !model || model->materialSlots.empty();
                if ((!builtin && !model) || a_slot < 0 ||
                    (single ? a_slot != 0 : static_cast<std::size_t>(a_slot) >= model->materialSlots.size()))
                {
                    return R::failure({ErrorCategory::InvalidArgument, "MaterialParameter.slot"});
                }
                const std::string_view slot = single ? std::string_view("default") : model->materialSlots[a_slot].id;
                std::string_view id;
                if (model)
                {
                    const auto &fallback =
                        single ? model->materialAssetId : model->materialSlots[a_slot].materialAssetId;
                    if (fallback)
                    {
                        id = *fallback;
                    }
                }

                // 描画側と同じ順で既定値、Object、保存 Slot、実行中の Slot を重ねる
                const auto *material = *component.try_value();
                const bool active = material && material->is_active();
                if (slot == "default")
                {
                    if (active && !material->material_id().empty())
                    {
                        id = material->material_id();
                    }
                    if (!renderer.material_override().empty())
                    {
                        id = renderer.material_override();
                    }
                }
                const auto apply = [&](std::span<const MaterialSlotOverride> a_slots)
                {
                    auto found = std::ranges::find(a_slots, slot, &MaterialSlotOverride::slotId);
                    if (found != a_slots.end())
                    {
                        id = found->materialAssetId;
                    }
                };
                if (active)
                {
                    apply(material->slot_overrides());
                }
                apply(renderer.live_slots());

                const auto *program = !id.empty() && services.materialProgram ? services.materialProgram(id) : nullptr;
                if (!program)
                {
                    return R::failure({ErrorCategory::InvalidArgument, "MaterialParameter.material"});
                }
                const std::string_view name(a_name.data, a_name.size);
                const auto binding = std::ranges::find(program->parameters, name, &MaterialParameterBinding::name);
                if (binding == program->parameters.end())
                {
                    return R::failure({ErrorCategory::InvalidArgument, "MaterialParameter.name"});
                }
                if (a_width && a_width != binding->width)
                {
                    return R::failure({ErrorCategory::InvalidArgument, "MaterialParameter.type"});
                }
                return renderer.set_material_parameter(slot, id, name, {a_values, a_width});
            });
    }

    /// @brief 描画対象の Base Color を変更する
    static CueScriptStatus CUE_SCRIPT_CALL set_base_color(void *a_context, CueScriptEntity a_target,
                                                        const float *a_color) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) -> Result<void>
        {
            auto component = a_world.get_component<MeshRendererComponent>(entity(a_target));
            if (!component.has_value())
            {
                return Result<void>::failure(*component.try_error());
            }
            const auto value = a_color ? std::optional{std::array{a_color[0], a_color[1], a_color[2], a_color[3]}}
                                       : std::nullopt;
            return (*component.try_value())->set_base_color(value);
        });
    }

    /// @brief 所属 Scene の読込済み Material を保持し、GPU 登録後に差し替える
    static CueScriptStatus CUE_SCRIPT_CALL set_material(void *a_context, CueScriptEntity a_owner,
                                                        CueScriptEntity a_target, CueScriptAssetRequest a_request) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            auto mesh = a_world.get_component<MeshRendererComponent>(entity(a_target));
            if (!mesh.has_value())
            {
                return Result<void>::failure(*mesh.try_error());
            }
            if (a_request.world == 0 && a_request.value == 0)
            {
                return (*mesh.try_value())->set_material_override({});
            }
            auto scope = asset_scope(a_context, a_owner, a_request);
            auto targetScene = a_world.scene_instance(entity(a_target));
            if (!scope.has_value() || !targetScene.has_value() || (*scope.try_value())->scene != *targetScene.try_value() ||
                !a_state.sceneServices.retainMaterial)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.material.scope"});
            }
            const auto &references = (*scope.try_value())->references;
            const auto found = references.find(a_request.value);
            if (found == references.end())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.asset_request.handle"});
            }
            auto loaded = found->second.poll();
            if (!loaded.has_value())
            {
                return Result<void>::failure(*loaded.try_error());
            }
            const auto *material = loaded.try_value()->has_value()
                ? std::get_if<std::shared_ptr<const MaterialResource>>(&**loaded.try_value()) : nullptr;
            if (!material || !*material)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Script.material.not_ready"});
            }
            auto retained = a_state.sceneServices.retainMaterial(*targetScene.try_value(), *material);
            if (!retained.has_value())
            {
                return retained;
            }
            return (*mesh.try_value())->set_material_override((*material)->material.assetId);
        });
    }

    /// @brief 生存中の所属 World と読み込み Ticket の組を照合する
    static bool valid_scene_request(World &a_world, const State &a_state, CueScriptEntity a_owner,
                                    CueScriptSceneRequest a_request)
    {
        if (a_request.value == 0 || a_request.world != a_owner.world)
        {
            return false;
        }
        auto scene = a_world.scene_instance(entity(a_owner));
        // Disable / Stop では失効直前の所有者として自分の要求だけを取り消せる
        auto owner = scene.has_value() ? std::optional{scene.take_value()} : a_state.releasing_scene(a_owner);
        return owner && (!a_state.sceneServices.ownsRequest || a_state.sceneServices.ownsRequest(a_request.value, *owner));
    }

    /// @brief World を変更せず、背景の Scene / Prefab 準備だけを予約する
    static CueScriptStatus CUE_SCRIPT_CALL request_scene(void *a_context, CueScriptEntity a_owner, CueScriptString a_id,
                                                        std::uint32_t a_prefab, CueScriptSceneRequest *a_request) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            const auto &request = a_prefab ? a_state.sceneServices.requestPrefab : a_state.sceneServices.request;
            const auto owner = a_world.scene_instance(entity(a_owner));
            if (!request || !a_request || !a_id.data || a_id.size == 0 || a_id.size > 1024 || !owner.has_value())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.scene_load.arguments"});
            }
            auto submitted = request(*owner.try_value(), std::string_view(a_id.data, a_id.size));
            if (!submitted.has_value())
            {
                return Result<void>::failure(*submitted.try_error());
            }
            *a_request = {a_owner.world, *submitted.try_value()};
            return Result<void>::success();
        });
    }

    /// @brief Handle の世代から所属 Scene を解決し、操作後の状態だけを出力に渡す
    static CueScriptStatus CUE_SCRIPT_CALL timeline(void *a_context, CueScriptEntity a_owner, CueScriptString a_id,
                                                    std::uint32_t a_operation, double a_value, std::uint32_t a_loop,
                                                    CueScriptTimelineInfo *a_info) noexcept
    {
        const auto invoke = [&](World &a_world, State &a_state) -> Result<void>
        {
            auto owner = a_world.scene_instance(entity(a_owner));
            if (!owner.has_value() || !a_info || !a_state.sceneServices.timeline || !a_id.data || !a_id.size ||
                a_id.size > 1024 || a_loop > 1)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.timeline.arguments"});
            }
            auto result = a_state.sceneServices.timeline(*owner.try_value(), {a_id.data, a_id.size}, a_operation,
                                                         a_value, a_loop != 0);
            if (!result.has_value())
            {
                return Result<void>::failure(*result.try_error());
            }
            *a_info = result.take_value();
            return Result<void>::success();
        };
        // ホットリロード時の状態復元では読取だけを許可する
        return a_operation == CUE_TIMELINE_INFO ? world_call<true>(a_context, invoke) : world_call(a_context, invoke);
    }

    /// @brief 負数を符号なしに変換する前に拒否し、発行元の Scene にだけ要求を登録する
    static CueScriptStatus CUE_SCRIPT_CALL prepare_pool(void *a_context, CueScriptEntity a_owner, CueScriptString a_id,
                                                       std::int32_t a_initial, std::int32_t a_growth,
                                                       std::int32_t a_maximum, CueScriptSceneRequest *a_value) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            auto owner = a_world.scene_instance(entity(a_owner));
            if (!owner.has_value() || !a_value || !a_state.sceneServices.preparePool || !a_id.data || !a_id.size ||
                a_id.size > 1024 || a_initial < 0 || a_growth < 0 || a_maximum <= 0)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.prepare_pool.arguments"});
            }
            const ObjectPoolSettings settings{static_cast<std::size_t>(a_initial), static_cast<std::size_t>(a_growth),
                                              static_cast<std::size_t>(a_maximum)};
            auto submitted = a_state.sceneServices.preparePool(*owner.try_value(), {a_id.data, a_id.size}, settings);
            if (!submitted.has_value())
            {
                return Result<void>::failure(*submitted.try_error());
            }
            *a_value = {a_owner.world, *submitted.try_value()};
            return Result<void>::success();
        });
    }

    /// @brief 取得要求と同じ所有者検証を通して現在の空き数を返す
    static CueScriptStatus CUE_SCRIPT_CALL pool_info(void *a_context, CueScriptEntity a_owner,
                                                    CueScriptSceneRequest a_request, CueScriptPoolInfo *a_value) noexcept
    {
        return world_call<true>(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_value || !a_state.sceneServices.poolStats || !valid_scene_request(a_world, a_state, a_owner, a_request))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.pool_info.arguments"});
            }
            auto stats = a_state.sceneServices.poolStats(a_request.value);
            if (!stats.has_value())
            {
                return Result<void>::failure(*stats.try_error());
            }
            const auto &value = *stats.try_value();
            *a_value = {static_cast<std::int32_t>(value.capacity), static_cast<std::int32_t>(value.available),
                        static_cast<std::int32_t>(value.inUse), static_cast<std::int32_t>(value.pending),
                        static_cast<std::int32_t>(value.maxCapacity)};
            return Result<void>::success();
        });
    }

    /// @brief 更新中は準備済みの個体を公開するだけで、構造変更と I/O を発生させない
    static CueScriptStatus CUE_SCRIPT_CALL acquire_pool(void *a_context, CueScriptEntity a_owner,
                                                       CueScriptSceneRequest a_request, CueScriptEntity *a_value) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_value || !a_state.sceneServices.acquirePool || !valid_scene_request(a_world, a_state, a_owner, a_request))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.acquire_pool.arguments"});
            }
            auto acquired = a_state.sceneServices.acquirePool(a_request.value);
            if (!acquired.has_value())
            {
                return Result<void>::failure(*acquired.try_error());
            }
            *a_value = entity(*acquired.try_value());
            return Result<void>::success();
        });
    }

    /// @brief 古い世代や一般の Object は回収せず、呼び出し元から false で区別できるようにする
    static CueScriptStatus CUE_SCRIPT_CALL return_to_pool(void *a_context, CueScriptEntity a_target,
                                                         std::uint32_t *a_value) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_value || !a_state.sceneServices.returnToPool)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.return_to_pool.arguments"});
            }
            *a_value = 0;
            auto instance = a_world.scene_instance(entity(a_target));
            if (!instance.has_value())
            {
                return instance.try_error()->category == ErrorCategory::InvalidArgument
                           ? Result<void>::success() : Result<void>::failure(*instance.try_error());
            }
            auto returned = a_state.sceneServices.returnToPool(*instance.try_value());
            if (!returned.has_value())
            {
                return Result<void>::failure(*returned.try_error());
            }
            *a_value = *returned.try_value() ? 1u : 0u;
            return Result<void>::success();
        });
    }

    /// @brief バックグラウンド処理の結果を待たずに現在の状態を返す
    static CueScriptStatus CUE_SCRIPT_CALL scene_load_status(void *a_context, CueScriptEntity a_owner,
                                                            CueScriptSceneRequest a_request, std::uint32_t *a_value) noexcept
    {
        return world_call<true>(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_value || !a_state.sceneServices.status || !valid_scene_request(a_world, a_state, a_owner, a_request))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.scene_status.arguments"});
            }
            auto result = a_state.sceneServices.status(a_request.value);
            if (!result.has_value())
            {
                return Result<void>::failure(*result.try_error());
            }
            *a_value = *result.try_value();
            return Result<void>::success();
        });
    }

    /// @brief World へ公開済みの実体だけを返す
    static CueScriptStatus CUE_SCRIPT_CALL loaded_scene(void *a_context, CueScriptEntity a_owner,
                                                        CueScriptSceneRequest a_request, CueScriptSceneInstance *a_value) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_value || !a_state.sceneServices.instance || !valid_scene_request(a_world, a_state, a_owner, a_request))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.scene_instance.arguments"});
            }
            auto result = a_state.sceneServices.instance(a_request.value);
            if (!result.has_value())
            {
                return Result<void>::failure(*result.try_error());
            }
            const auto &instance = *result.try_value();
            *a_value = {instance.world, instance.index, instance.generation};
            return Result<void>::success();
        });
    }

    /// @brief 公開前の読み込みを取り消す
    static CueScriptStatus CUE_SCRIPT_CALL cancel_scene_load(void *a_context, CueScriptEntity a_owner,
                                                            CueScriptSceneRequest a_request) noexcept
    {
        // 交換確定後の旧世代に限り、未公開の読み込み要求の取消先を引き継ぐ
        return world_call<true>(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_state.sceneServices.cancel || !valid_scene_request(a_world, a_state, a_owner, a_request))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.scene_cancel.arguments"});
            }
            return a_state.sceneServices.cancel(a_request.value);
        });
    }

    /// @brief 読込要求とは別に、公開済みの Instance だけのアンロードを予約する
    static CueScriptStatus CUE_SCRIPT_CALL unload_scene(void *a_context, CueScriptEntity a_owner,
                                                        CueScriptSceneInstance a_scene) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_state.sceneServices.unload || a_scene.world != a_owner.world ||
                (!a_world.scene_instance(entity(a_owner)).has_value() && !a_state.releasing_scene(a_owner)))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.scene_unload.arguments"});
            }
            return a_state.sceneServices.unload({a_scene.world, a_scene.index, a_scene.generation});
        });
    }

    /// @brief 保存先は Host が指定した Session のみで利用できる。例外は共通の ABI 境界で止める
    template <typename Callback>
    static CueScriptStatus save_call(void *a_context, Callback a_callback) noexcept
    {
        const auto *state = static_cast<const State *>(a_context);
        if (!state || state->ownerThread != std::this_thread::get_id())
        {
            return status(1, "Script.saves.owner_thread");
        }
        return world_call(a_context, [&](World &, State &a_state) -> Result<void>
        {
            if (!a_state.saves)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Script.saves.unavailable"});
            }
            return a_callback(*a_state.saves);
        });
    }

    /// @brief 一覧の所有権は Engine に残し、Script 側のメモリへコピーする
    static CueScriptStatus CUE_SCRIPT_CALL list_save_slots(void *a_context, void *a_target,
                                                          CueScriptSlotsCallback a_receive) noexcept
    {
        return save_call(a_context, [&](IScriptSaveStorage &a_saves) -> Result<void>
        {
            if (!a_target || !a_receive)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.saves.list"});
            }
            auto slots = a_saves.list();
            if (!slots.has_value())
            {
                return Result<void>::failure(*slots.try_error());
            }
            if (!a_receive(a_target, slots.try_value()->data(), slots.try_value()->size()))
            {
                return Result<void>::failure({ErrorCategory::PlatformFailure, "Script.saves.list_copy"});
            }
            return Result<void>::success();
        });
    }

    /// @brief 未保存の場合だけ受取関数を呼ばず、保存済みの空データと区別する
    static CueScriptStatus CUE_SCRIPT_CALL load_slot(void *a_context, std::uint32_t a_slot, void *a_target,
                                                     CueScriptBytesCallback a_receive) noexcept
    {
        return save_call(a_context, [&](IScriptSaveStorage &a_saves) -> Result<void>
        {
            if (!a_target || !a_receive)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.saves.load"});
            }
            auto loaded = a_saves.load(a_slot);
            if (!loaded.has_value())
            {
                return Result<void>::failure(*loaded.try_error());
            }
            const auto &bytes = *loaded.try_value();
            if (bytes && !a_receive(a_target, bytes->data(), bytes->size()))
            {
                return Result<void>::failure({ErrorCategory::PlatformFailure, "Script.saves.load_copy"});
            }
            return Result<void>::success();
        });
    }

    /// @brief 置換成功と電源断耐性の確認を別々に返す
    static CueScriptStatus CUE_SCRIPT_CALL save_slot(void *a_context, std::uint32_t a_slot, const void *a_data,
                                                    std::uint64_t a_size, std::uint32_t *a_durable) noexcept
    {
        return save_call(a_context, [&](IScriptSaveStorage &a_saves) -> Result<void>
        {
            if (!a_durable || (!a_data && a_size) || a_size > (std::numeric_limits<std::size_t>::max)())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.saves.save"});
            }
            auto saved = a_saves.save(a_slot, {static_cast<const std::byte *>(a_data), static_cast<std::size_t>(a_size)});
            if (!saved.has_value())
            {
                return Result<void>::failure(*saved.try_error());
            }
            *a_durable = *saved.try_value() ? 1u : 0u;
            return Result<void>::success();
        });
    }

    /// @brief 削除対象がなかった場合も正常終了として返す
    static CueScriptStatus CUE_SCRIPT_CALL remove_slot(void *a_context, std::uint32_t a_slot,
                                                      std::uint32_t *a_removed) noexcept
    {
        return save_call(a_context, [&](IScriptSaveStorage &a_saves) -> Result<void>
        {
            if (!a_removed)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.saves.remove"});
            }
            auto removed = a_saves.remove(a_slot);
            if (!removed.has_value())
            {
                return Result<void>::failure(*removed.try_error());
            }
            *a_removed = *removed.try_value() ? 1u : 0u;
            return Result<void>::success();
        });
    }

    /// @brief 旧 ABI の発音元には、実行中の Script を使用する
    static CueScriptStatus CUE_SCRIPT_CALL play_sound(void *a_context, CueScriptString a_id, float a_gain) noexcept
    {
        return play_entity_sound(a_context, {}, a_id, a_gain);
    }

    /// @brief 発音元の貸出世代を検証し、停止通知と個別音量を Session に渡す
    static CueScriptStatus CUE_SCRIPT_CALL play_entity_sound(void *a_context, CueScriptEntity a_source,
                                                            CueScriptString a_id, float a_gain) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_id.data || !(a_gain >= 0.0f && a_gain <= 1.0f))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.play_sound.arguments"});
            }
            const std::string_view clipId(a_id.data, a_id.size);
            if (!is_valid_uuid_text(clipId))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.play_sound.clip_id"});
            }
            if (a_source.world || a_state.callbackRecord)
            {
                const auto source = a_source.world ? entity(a_source) : a_state.callbackRecord->entity;
                if (a_world.was_returned(source))
                {
                    return Result<void>::success();
                }
                auto owner = a_world.pool_stop_token(source);
                if (owner.has_value() && owner.try_value()->stop_possible())
                {
                    if (!a_state.audioServices.playOwnedSound)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidState, "Script.play_sound.owner_unavailable"});
                    }
                    return a_state.audioServices.playOwnedSound(clipId, a_gain, owner.take_value());
                }
                if (!owner.has_value() && (a_source.world || owner.try_error()->category != ErrorCategory::InvalidArgument))
                {
                    return Result<void>::failure(*owner.try_error());
                }
            }
            if (!a_state.audioServices.playSound)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Script.play_sound.not_configured"});
            }
            return a_state.audioServices.playSound(clipId, a_gain);
        });
    }

    /// @brief Mixer の対象と有限な音量を検証して Session に渡す
    static CueScriptStatus CUE_SCRIPT_CALL set_audio_volume(void *a_context, std::uint32_t a_bus, float a_volume) noexcept
    {
        return world_call(a_context, [&](World &, State &a_state) -> Result<void>
        {
            if (a_bus > CUE_SCRIPT_AUDIO_SFX || !(a_volume >= 0.0f && a_volume <= 1.0f))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.audio_volume.arguments"});
            }
            if (!a_state.audioServices.setVolume)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Script.audio_volume.not_configured"});
            }
            return a_state.audioServices.setVolume(static_cast<ScriptAudioBus>(a_bus), a_volume);
        });
    }

    /// @brief Ray と Shape の命中結果を同じ ABI に変換する。未命中なら出力を初期化する
    static Result<void> write_ray_hit(const Result<std::optional<PhysicsRayHit>> &a_hit, CueScriptRayHit &a_output)
    {
        if (!a_hit.has_value())
        {
            return Result<void>::failure(*a_hit.try_error());
        }
        a_output = {};
        if (const auto &value = *a_hit.try_value())
        {
            a_output = {entity(value->entity), {value->position.x, value->position.y, value->position.z},
                         {value->normal.x, value->normal.y, value->normal.z}, value->distance};
        }
        return Result<void>::success();
    }

    /// @brief 借用入力を World の Ray に変換し、最も近い 1 件を ABI の所有値として返す
    static CueScriptStatus CUE_SCRIPT_CALL raycast(void *a_context, CueScriptEntity a_ignored, const float *a_origin,
                                                   const float *a_direction, float a_distance,
                                                   std::uint32_t a_includeTriggers, CueScriptRayHit *a_output) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_state.physicsServices.raycast || !a_origin || !a_direction || !a_output || a_includeTriggers > 1u)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.raycast.arguments"});
            }
            const PhysicsRay ray{{a_origin[0], a_origin[1], a_origin[2]},
                                 {a_direction[0], a_direction[1], a_direction[2]}, a_distance,
                                 entity(a_ignored), a_includeTriggers != 0};
            const auto hit = a_state.physicsServices.raycast(a_world, ray);
            return write_ray_hit(hit, *a_output);
        });
    }

    /// @brief Ray または Shape を照会し、接触位置と法線を ABI で返す
    static CueScriptStatus CUE_SCRIPT_CALL physics_cast(void *a_context, CueScriptEntity a_ignored,
        const CueScriptPhysicsCast *a_cast, CueScriptRayHit *a_output) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            const auto &services = a_state.physicsServices;
            if (!a_cast || !a_output || a_cast->includesTriggers > 1u || a_cast->kind > 2u ||
                (a_cast->kind == 0 ? !services.raycast : !services.castShape))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.physics_cast.arguments"});
            }
            const PhysicsRay path{{a_cast->origin[0], a_cast->origin[1], a_cast->origin[2]},
                {a_cast->direction[0], a_cast->direction[1], a_cast->direction[2]}, a_cast->distance,
                entity(a_ignored), a_cast->includesTriggers != 0, a_cast->layers};
            const auto hit = a_cast->kind == 0 ? services.raycast(a_world, path)
                : services.castShape(a_world, {path, a_cast->radius, a_cast->kind == 1 ? 0.0f : a_cast->halfHeight});
            return write_ray_hit(hit, *a_output);
        });
    }

    /// @brief 接触した Entity を値に変換し、Script のコピー処理へ呼出中だけ貸し出す
    static CueScriptStatus CUE_SCRIPT_CALL overlap_box(void *a_context, CueScriptEntity a_ignored,
        const float *a_center, const float *a_extents, std::uint32_t a_layers, std::uint32_t a_includesTriggers,
        void *a_output, CueScriptOverlapCallback a_callback) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_state.physicsServices.overlapBox || !a_center || !a_extents || !a_callback || a_includesTriggers > 1u)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.overlap_box.arguments"});
            }
            const PhysicsBoxOverlap box{{a_center[0], a_center[1], a_center[2]},
                {a_extents[0], a_extents[1], a_extents[2]}, entity(a_ignored), a_includesTriggers != 0, a_layers};
            const auto hits = a_state.physicsServices.overlapBox(a_world, box);
            if (!hits.has_value())
            {
                return Result<void>::failure(*hits.try_error());
            }
            std::vector<CueScriptEntity> entities;
            entities.reserve(hits.try_value()->size());
            for (const auto &handle : *hits.try_value())
            {
                entities.push_back(entity(handle));
            }
            if (entities.size() > (std::numeric_limits<std::uint32_t>::max)() ||
                a_callback(a_output, entities.data(), static_cast<std::uint32_t>(entities.size())) == 0)
            {
                return Result<void>::failure({ErrorCategory::PlatformFailure, "Script.overlap_box.copy"});
            }
            return Result<void>::success();
        });
    }

    /// @brief 共有クリップの実体を触らず、World 更新後の音声同期で対象の変更だけを届ける
    static CueScriptStatus CUE_SCRIPT_CALL control_audio_source(void *a_context, CueScriptEntity a_entity,
                                                                std::uint32_t a_operation, float a_gain) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) -> Result<void>
        {
            auto found = a_world.get_component<AudioSourceComponent>(entity(a_entity));
            if (!found.has_value())
            {
                return Result<void>::failure(*found.try_error());
            }
            auto &source = **found.try_value();
            if (a_operation == 1 && !source.clipId.empty())
            {
                ++source.playGeneration;
                source.isPlaying = true;
            }
            else if (a_operation == 2)
            {
                source.isPlaying = false;
            }
            else if (a_operation == 3 && a_gain >= 0.0f && a_gain <= 1.0f)
            {
                source.gain = a_gain;
            }
            else
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.audio_source.arguments"});
            }
            return Result<void>::success();
        });
    }

    /// @brief 借用した構造体は同期呼出中に消費し、Component の値だけを変更する
    static CueScriptStatus CUE_SCRIPT_CALL set_visual(void *a_context, CueScriptEntity a_entity,
                                                      const CueScriptVisual *a_value) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) -> Result<void>
        {
            if (!a_value)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.visual.missing"});
            }
            return apply_visual(a_world, entity(a_entity), *a_value);
        });
    }

    /// @brief 公開前の描画資源を Scene の所有者へ託し、GPU 完了まで旧描画を保持する
    static CueScriptStatus CUE_SCRIPT_CALL visual_asset(void *a_context, CueScriptEntity a_entity,
        std::int32_t a_slot, std::uint32_t a_operation, CueScriptString a_id, std::uint32_t *a_status) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            auto owner = a_world.scene_instance(entity(a_entity));
            auto mesh = a_world.get_component<MeshRendererComponent>(entity(a_entity));
            if (!a_status || (a_id.size && !a_id.data) || !owner.has_value() || !mesh.has_value() ||
                !*mesh.try_value() || !a_state.sceneServices.visualAsset)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.visual.asset"});
            }
            auto result = a_state.sceneServices.visualAsset(entity(a_entity), *owner.try_value(), a_slot, a_operation,
                a_id.size ? std::string_view(a_id.data, a_id.size) : std::string_view{});
            if (!result.has_value())
            {
                return Result<void>::failure(*result.try_error());
            }
            *a_status = *result.try_value();
            return Result<void>::success();
        });
    }

    /// @brief 移動要求は Agent が属する Entity の現在の世代で受け付け、NavMesh 生成後に結果を確定する
    static CueScriptStatus CUE_SCRIPT_CALL navigation(void *a_context, CueScriptEntity a_entity,
        std::uint32_t a_operation, const float *a_goal, std::uint32_t *a_status) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) -> Result<void>
        {
            auto result = a_world.get_component<NavigationComponent>(entity(a_entity));
            if (!result.has_value())
            {
                return Result<void>::failure(*result.try_error());
            }
            auto *component = *result.try_value();
            if (!component || component->settings.role != NavigationRole::Agent || !a_status || a_operation > 2)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.navigation.agent"});
            }
            if (a_operation == 1)
            {
                if (!a_goal || !math::is_finite(math::float3{a_goal[0], a_goal[1], a_goal[2]}))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.navigation.goal"});
                }
                const math::float3 goal{a_goal[0], a_goal[1], a_goal[2]};
                if (component->destination != goal || component->status != NavigationStatus::Moving)
                {
                    component->destination = goal;
                    component->status = NavigationStatus::Pending;
                }
            }
            else if (a_operation == 2)
            {
                component->status = NavigationStatus::Idle;
            }
            *a_status = static_cast<std::uint32_t>(component->status);
            return Result<void>::success();
        });
    }

    /// @brief Dynamic Body の力を物理シミュレーションへ予約する
    static CueScriptStatus CUE_SCRIPT_CALL add_force(void *a_context, CueScriptEntity a_entity,
                                                     const float *a_value) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_state.physicsServices.addForce || !a_value)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.add_force.arguments"});
            }
            return a_state.physicsServices.addForce(a_world, entity(a_entity), {a_value[0], a_value[1], a_value[2]});
        });
    }

    /// @brief Dynamic Body の力積を物理シミュレーションへ予約する
    static CueScriptStatus CUE_SCRIPT_CALL add_impulse(void *a_context, CueScriptEntity a_entity,
                                                       const float *a_value) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            if (!a_state.physicsServices.addImpulse || !a_value)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.add_impulse.arguments"});
            }
            return a_state.physicsServices.addImpulse(a_world, entity(a_entity), {a_value[0], a_value[1], a_value[2]});
        });
    }

    /// @brief 未接続の Host では Unknown を返し、Script が照会しただけで停止しないようにする
    static CueScriptStatus CUE_SCRIPT_CALL get_hardware_status(void *a_context, std::uint32_t a_feature,
                                                               CueScriptHardwareStatus *a_out) noexcept
    {
        return world_call(a_context, [&](World &, State &a_state) -> Result<void>
        {
            if (!a_out || a_feature >= static_cast<std::uint32_t>(HardwareFeature::Count))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.hardware.arguments"});
            }
            const auto feature = static_cast<HardwareFeature>(a_feature);
            const auto status = a_state.display ? a_state.display->hardware.status(feature) : HardwareFeatureStatus{};
            *a_out = {status.isSupported, status.isAvailable, status.isRequested, status.isEnabled,
                      static_cast<std::uint32_t>(status.reason)};
            return Result<void>::success();
        });
    }

    /// @brief 表示設定の ABI はネイティブ Window と Host の寿命を公開しない
    static CueScriptStatus CUE_SCRIPT_CALL get_display_settings(void *a_context, CueScriptDisplaySettings *a_out) noexcept
    {
        return world_call(a_context, [&](World &, State &a_state) -> Result<void>
        {
            if (!a_out || !a_state.display)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Script.display.unavailable"});
            }
            const auto &v = a_state.display->settings;
            *a_out = {v.width, v.height, v.maxFps, static_cast<std::uint32_t>(v.mode), v.monitor, v.refreshHz,
                      v.aspectWidth, v.aspectHeight, v.isVSyncEnabled, v.isTearingAllowed};
            return Result<void>::success();
        });
    }

    /// @brief 同じ Tick で複数要求された場合は最後の妥当な値だけを残す
    static CueScriptStatus CUE_SCRIPT_CALL set_display_settings(void *a_context,
                                                                const CueScriptDisplaySettings *a_value) noexcept
    {
        return world_call(a_context, [&](World &, State &a_state) -> Result<void>
        {
            if (!a_value || !a_state.display || a_value->vsync > 1 || a_value->tearing > 1)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.display.arguments"});
            }
            const auto &v = *a_value;
            DisplaySettings value{v.width, v.height, v.maxFps, static_cast<DisplayMode>(v.mode), v.monitor,
                                  v.refreshHz, v.aspectWidth, v.aspectHeight, v.vsync != 0, v.tearing != 0};
            if (!value.is_valid())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.display.invalid"});
            }
            if (value != a_state.display->settings)
            {
                a_state.display->settings = value;
                ++a_state.display->revision;
            }
            return Result<void>::success();
        });
    }

    /// @brief 保存先と既定割当は Session 所有とし、ゲームコードからのパス指定を受け付けない
    static CueScriptStatus CUE_SCRIPT_CALL input_profile(void *a_context, std::uint32_t a_operation,
                                                         std::uint32_t a_player) noexcept
    {
        return save_call(a_context, [&](IScriptSaveStorage &a_saves)
        {
            auto &state = *static_cast<State *>(a_context);
            return a_saves.input_profile(static_cast<InputProfileOperation>(a_operation), a_player,
                                         state.defaultInputActions, state.inputActions);
        });
    }

    /// @brief 表示値だけを World に移し、Scene の既定文言と Editor の履歴を変更しない
    static CueScriptStatus CUE_SCRIPT_CALL set_ui_text(void *a_context, CueScriptEntity a_entity,
                                                       CueScriptString a_text) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) -> Result<void>
        {
            if (a_text.size > k_maxGameUiTextBytes || (a_text.size && !a_text.data))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.set_ui_text.arguments"});
            }
            const std::string_view value(a_text.data ? a_text.data : "", a_text.size);
            if (!is_valid_utf8_text(value) || value.find_first_of("\r\n") != std::string_view::npos)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.set_ui_text.utf8"});
            }
            auto component = a_world.get_component<GameUiComponent>(entity(a_entity));
            if (!component.has_value())
            {
                return Result<void>::failure(*component.try_error());
            }
            auto &element = (*component.try_value())->element;
            if (element.kind == GameUiElementKind::Canvas || element.kind == GameUiElementKind::Image)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.set_ui_text.kind"});
            }
            element.text.assign(value);
            return Result<void>::success();
        });
    }

    /// @brief 対象 Entity が所有する UI 操作値だけを借用し、ABI に所有値として返す
    static CueScriptStatus CUE_SCRIPT_CALL get_ui_value(void *a_context, CueScriptEntity a_entity,
                                                        float *a_value) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) -> Result<void>
        {
            if (!a_value)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.get_ui_value.arguments"});
            }
            const auto ui = a_world.get_component<const GameUiComponent>(entity(a_entity));
            if (!ui.has_value())
            {
                return Result<void>::failure(*ui.try_error());
            }
            *a_value = (*ui.try_value())->value;
            return Result<void>::success();
        });
    }

    /// @brief 操作用の属性または Bar だけを変更する。Button の押下状態は入力側が管理する
    static CueScriptStatus CUE_SCRIPT_CALL set_ui_value(void *a_context, CueScriptEntity a_entity,
                                                        float a_value) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &) -> Result<void>
        {
            if (!(0.0f <= a_value && a_value <= 1.0f))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.set_ui_value.arguments"});
            }
            auto ui = a_world.get_component<GameUiComponent>(entity(a_entity));
            if (!ui.has_value())
            {
                return Result<void>::failure(*ui.try_error());
            }
            auto &component = **ui.try_value();
            const auto kind = component.element.kind;
            if (kind != GameUiElementKind::Bar && kind != GameUiElementKind::Slider && kind != GameUiElementKind::Checkbox)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.set_ui_value.kind"});
            }
            component.value = kind == GameUiElementKind::Checkbox ? (a_value >= 0.5f ? 1.0f : 0.0f) : a_value;
            return Result<void>::success();
        });
    }

    /// @brief Callback 中の World 所有 Thread だけが再生状態を変更する。入力不正時は元の状態を維持する
    static CueScriptStatus CUE_SCRIPT_CALL control_effect(void *a_context, CueScriptEntity a_target,
        std::uint32_t a_action, double a_value, CueScriptString a_name) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            return script_detail::control_effect(a_world, entity(a_target), a_action, a_value, a_name,
                                                 a_state.sceneServices);
        });
    }

    /// @brief Callback の所有 World で検証済み Entity の Mesh へ再生操作を適用する
    template <typename Callback>
    static CueScriptStatus animation_call(void *a_context, CueScriptEntity a_target, Callback a_operation) noexcept
    {
        return world_call(a_context, [&](World &a_world, State &a_state) -> Result<void>
        {
            auto mesh = a_world.get_component<MeshRendererComponent>(entity(a_target));
            if (!mesh.has_value())
            {
                return Result<void>::failure(*mesh.try_error());
            }
            return a_operation(**mesh.try_value(), a_state.animationTimeSeconds);
        });
    }

    /// @brief Clip の切り替えを現在の Script Tick の姿勢から始める
    static CueScriptStatus CUE_SCRIPT_CALL play_animation(void *a_context, CueScriptEntity a_target,
        std::uint32_t a_clip, float a_start, float a_speed, float a_transition, std::uint32_t a_loop) noexcept
    {
        if (a_clip > (std::numeric_limits<std::uint16_t>::max)() || a_loop > 1)
        {
            return status(1, "Script.play_animation.arguments");
        }
        return animation_call(a_context, a_target, [&](MeshRendererComponent &a_mesh, double a_seconds)
        {
            return a_mesh.play_animation(static_cast<std::uint16_t>(a_clip), a_start, a_speed, a_loop != 0,
                                         a_transition, a_seconds);
        });
    }

    /// @brief 次の Update 境界で移動アニメーションが参照する速度を渡す
    static CueScriptStatus CUE_SCRIPT_CALL set_animation_speed(void *a_context, CueScriptEntity a_target,
                                                              float a_speed) noexcept
    {
        return animation_call(a_context, a_target, [&](MeshRendererComponent &a_mesh, double)
        {
            return a_mesh.set_animation_speed(a_speed);
        });
    }

    /// @brief 生の ABI 入力を縮小変換前に検査し、対象の Controller にだけ反映する
    static CueScriptStatus CUE_SCRIPT_CALL set_animation_parameter(void *a_context, CueScriptEntity a_target,
        CueScriptString a_name, std::uint32_t a_kind, double a_value) noexcept
    {
        if (!a_name.data || a_name.size == 0 || a_name.size > k_maxAnimationNameBytes ||
            a_kind > CUE_SCRIPT_ANIMATION_TRIGGER)
        {
            return status(1, "Script.set_animation_parameter.arguments");
        }
        const std::string_view name(a_name.data, a_name.size);
        return animation_call(a_context, a_target, [&](MeshRendererComponent &a_mesh, double)
        {
            return a_mesh.set_animation_parameter(name, static_cast<AnimationParameterKind>(a_kind), a_value);
        });
    }

    /// @brief 現在の時刻を維持して再生状態を変更する
    static CueScriptStatus CUE_SCRIPT_CALL set_animation_playing(void *a_context, CueScriptEntity a_target,
                                                               std::uint32_t a_playing) noexcept
    {
        if (a_playing > 1)
        {
            return status(1, "Script.set_animation_playing.arguments");
        }
        return animation_call(a_context, a_target, [&](MeshRendererComponent &a_mesh, double)
        {
            return a_mesh.set_animation_playing(a_playing != 0);
        });
    }

    /// @brief 秒単位の位置へ移動する
    static CueScriptStatus CUE_SCRIPT_CALL seek_animation(void *a_context, CueScriptEntity a_target, float a_seconds) noexcept
    {
        return animation_call(a_context, a_target, [&](MeshRendererComponent &a_mesh, double)
        {
            return a_mesh.seek_animation(a_seconds);
        });
    }

    /// @brief 装飾はクリック対象を変えず、前の Tick の要素を共有しない
    static CueScriptStatus CUE_SCRIPT_CALL draw_ui(void *a_context, const CueScriptUiShape *a_shape) noexcept
    {
        if (!callback_world(a_context) || !a_shape)
        {
            return status(1, "Script.draw_ui.arguments");
        }
        auto &state = *static_cast<State *>(a_context);
        const auto &c = a_shape->color;
        GameUiShape shape{static_cast<GameUiShapeKind>(a_shape->kind),
                          std::to_array(a_shape->geometry),
                          {c.r, c.g, c.b, c.a},
                          a_shape->thickness,
                          a_shape->layer};
        if (a_shape->kind > CUE_SCRIPT_UI_LINE)
        {
            return status(1, "Script.draw_ui.kind");
        }
        return state.submit_shape(std::move(shape));
    }

    /// @brief 頂点配列の寿命を DLL 呼出内に限定し、次の描画には複写した頂点だけを渡す
    static CueScriptStatus CUE_SCRIPT_CALL draw_polygon(void *a_context, const CueScriptUiPoint *a_points,
                                                        std::uint32_t a_count, CueScriptUiColor a_color,
                                                        float a_thickness, std::uint32_t a_layer) noexcept
    {
        static_assert(CUE_SCRIPT_UI_MAX_POLYGON_POINTS == k_maxGameUiPolygonPoints);
        if (!callback_world(a_context) || !a_points || a_count < 3 || a_count > k_maxGameUiPolygonPoints)
        {
            return status(1, "Script.draw_polygon.arguments");
        }
        try
        {
            GameUiShape shape{
                GameUiShapeKind::Polygon, {}, {a_color.r, a_color.g, a_color.b, a_color.a}, a_thickness, a_layer};
            shape.points.reserve(a_count);
            for (const auto &p : std::span{a_points, a_count})
            {
                shape.points.push_back({p.x, p.y});
            }
            return static_cast<State *>(a_context)->submit_shape(std::move(shape));
        }
        catch (...)
        {
            return status(2, "Script.draw_polygon.allocation");
        }
    }

    /// @brief 画像は UI の入力枠に混ぜず、描画時に参照する ID と変換だけを複写する
    static CueScriptStatus CUE_SCRIPT_CALL draw_image(void *a_context, const CueScriptUiImage *a_image) noexcept
    {
        if (!callback_world(a_context) || !a_image || !a_image->texture.data || a_image->texture.size != 36 ||
            !is_valid_uuid_text({a_image->texture.data, a_image->texture.size}))
        {
            return status(1, "Script.draw_image.arguments");
        }
        try
        {
            const auto &c = a_image->color;
            GameUiShape shape{
                GameUiShapeKind::Image, std::to_array(a_image->rect), {c.r, c.g, c.b, c.a}, 0, a_image->layer};
            shape.textureAssetId.assign(a_image->texture.data, a_image->texture.size);
            shape.rotationDegrees = a_image->rotationDegrees;
            shape.pivot = {a_image->pivot.x, a_image->pivot.y};
            shape.slices = std::to_array(a_image->slices);
            return static_cast<State *>(a_context)->submit_shape(std::move(shape));
        }
        catch (...)
        {
            return status(2, "Script.draw_image.allocation");
        }
    }

    /// @brief 装飾の種別にかかわらず同じ更新境界と件数上限を使う
    CueScriptStatus submit_shape(GameUiShape a_shape) noexcept
    {
        if (!isUpdateCallback || !valid_game_ui_shape(a_shape))
        {
            return status(1, "Script.draw_ui.shape");
        }
        if (gameUiShapes.size() >= k_maxGameUiShapes)
        {
            return status(1, "Script.draw_ui.capacity");
        }
        try
        {
            gameUiShapes.push_back(std::move(a_shape));
            return {};
        }
        catch (...)
        {
            return status(2, "Script.draw_ui.allocation");
        }
    }

    /// @brief 旧 ABI は引き続きスタイル指定なしで受け付ける
    static CueScriptStatus CUE_SCRIPT_CALL game_ui(void *a_context, const CueScriptUiWidget *a_widget,
                                                   std::uint32_t *a_activated) noexcept
    {
        return styled_ui(a_context, a_widget, nullptr, a_activated);
    }

    /// @brief 今回の更新で組み立てた表示要素を Session に保持する
    static CueScriptStatus CUE_SCRIPT_CALL styled_ui(void *a_context, const CueScriptUiWidget *a_widget,
                                                     const CueScriptUiStyle *a_style,
                                                     std::uint32_t *a_activated) noexcept
    {
        try
        {
            if (!callback_world(a_context) || !a_widget || !a_activated)
            {
                return status(1, "Script.game_ui.arguments");
            }
            auto &state = *static_cast<State *>(a_context);
            if (!state.isUpdateCallback)
            {
                return status(1, "Script.game_ui.update_or_limit");
            }
            static_assert(static_cast<std::uint32_t>(GameUiKind::Label) == CUE_SCRIPT_UI_LABEL &&
                          static_cast<std::uint32_t>(GameUiKind::Button) == CUE_SCRIPT_UI_BUTTON &&
                          static_cast<std::uint32_t>(GameUiKind::Bar) == CUE_SCRIPT_UI_BAR);
            if (a_widget->kind > CUE_SCRIPT_UI_BAR || (a_widget->text.size && !a_widget->text.data))
            {
                return status(1, "Script.game_ui.arguments");
            }
            if (a_widget->text.size > k_maxGameUiTextBytes)
            {
                return status(1, "Script.game_ui.text_limit: " + std::to_string(a_widget->text.size) +
                                     " UTF-8 bytes (maximum " + std::to_string(k_maxGameUiTextBytes) + ")");
            }
            GameUiWidget widget;
            widget.kind = static_cast<GameUiKind>(a_widget->kind);
            widget.rect = {a_widget->x, a_widget->y, a_widget->width, a_widget->height};
            widget.fraction = a_widget->fraction;
            if (a_style)
            {
                const auto rgba = [](CueScriptUiColor a_value)
                { return std::array{a_value.r, a_value.g, a_value.b, a_value.a}; };
                widget.style = GameUiStyle{rgba(a_style->background), rgba(a_style->text),  rgba(a_style->border),
                                           rgba(a_style->fill),       a_style->borderWidth, a_style->radius,
                                           a_style->padding,          a_style->opacity};
                if (!valid_game_ui_style(widget))
                {
                    return status(1, "Script.game_ui.style");
                }
            }
            if (a_widget->text.size)
            {
                widget.text.assign(a_widget->text.data, a_widget->text.size);
            }
            if (!is_valid_utf8_text(widget.text))
            {
                return status(1, "Script.game_ui.invalid_utf8");
            }
            if (!valid_game_ui_rect(widget.rect) || !(widget.fraction >= 0.0f && widget.fraction <= 1.0f))
            {
                return status(1, "Script.game_ui.widget");
            }
            // 既存の操作対象を温存し、表示できない追加要素は押下を返さない
            if (state.gameUi.size() >= state.gameUiCapacity)
            {
                ++state.skippedGameUi;
                *a_activated = 0;
                return {};
            }
            const auto &input = state.input;
            widget.isHovered = input.isCaptured && input.hasPointer &&
                               hit_game_ui_button(widget, input.pointerX, input.pointerY) &&
                               state.game_ui_at(input.pointerX, input.pointerY) == state.gameUi.end();
            const auto index = state.gameUi.size();
            const auto owner = state.callbackRecord->token;
            // 引用付き CSV の改行は翻訳表に残し、単一行の表示用コピーだけを整える
            const bool hasLineBreak = widget.text.find_first_of("\r\n") != std::string::npos;
            if (hasLineBreak)
            {
                std::ranges::replace_if(widget.text, [](char a_char) { return a_char == '\r' || a_char == '\n'; }, ' ');
                if (!state.warnedGameUiLineBreak[index] || state.gameUiOwners[index] != owner)
                {
                    (void)report(a_context, 1, text("Script.game_ui.single_line: 改行を空白に置き換えて表示しました"));
                }
            }
            state.warnedGameUiLineBreak[index] = hasLineBreak;
            // 配置・文言・所有 Script が変わった Tick に、表示前の新しいボタンを反応させない
            const bool clicked = widget.kind == GameUiKind::Button && state.pressedGameUi &&
                                 index == state.pressedGameUiIndex && owner == state.pressedGameUiOwner &&
                                 widget.rect == state.pressedGameUi->rect && widget.text == state.pressedGameUi->text &&
                                 state.game_ui_at(input.pointerPressX, input.pointerPressY) == state.gameUi.end();
            state.gameUi.push_back(std::move(widget));
            state.gameUiOwners[index] = owner;
            *a_activated = clicked ? 1u : 0u;
            return {};
        }
        catch (...)
        {
            return status(2, "Script.game_ui.exception");
        }
    }

    /// @brief 旧 ABI と Engine 自身の通知には、Host が呼び出した Script の識別子を使う
    static CueScriptStatus CUE_SCRIPT_CALL report(void *a_context, std::uint32_t a_severity,
                                                  CueScriptString a_message) noexcept
    {
        return deliver_report(a_context, std::nullopt, a_severity, a_message);
    }

    /// @brief ABI 28 の発信元 Token を同じ Module の割当と照合する
    static CueScriptStatus CUE_SCRIPT_CALL report_instance(void *a_context, CueScriptInstance a_token,
                                                           std::uint32_t a_severity, CueScriptString a_message) noexcept
    {
        return deliver_report(a_context, a_token, a_severity, a_message);
    }

    /// @brief 明示要求の診断だけを Host の配送先へ送る。File / Platform 出力を直接決めない
    static CueScriptStatus deliver_report(void *a_context, std::optional<CueScriptInstance> a_token,
                                          std::uint32_t a_severity, CueScriptString a_message) noexcept
    {
        try
        {
            const auto *state = static_cast<State *>(a_context);
            if (!state || state->ownerThread != std::this_thread::get_id() || !state->callbackRecord ||
                !a_message.data || a_message.size > 4096 || a_severity > 3)
            {
                return status(1, "Script.report.arguments");
            }
            std::string message(a_message.data, a_message.size);
            if (!is_valid_utf8_text(message))
            {
                return status(1, "Script.report.text");
            }
            if (!state->reportCallback)
            {
                return status(1, "Script.report.not_configured");
            }
            // Host から直接呼んだ場合は検索を省き、Module 内で実行先が変わった場合だけ照合する
            const auto *sender = state->callbackRecord;
            if (a_token && *a_token != sender->token)
            {
                const auto found = std::ranges::find(state->records, *a_token, &Record::token);
                if (!*a_token || found == state->records.end() || !found->isReady || found->hasStopped)
                {
                    return status(1, "Script.report.instance");
                }
                sender = &*found;
            }
            state->reportCallback({a_severity, message, sender->descriptor.typeId, sender->descriptor.instanceId});
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.report.exception");
        }
    }
    /// @brief Module が所有する不変の型定義を参照する
    [[nodiscard]] const ScriptTypeDescriptor *find_type(std::string_view a_typeId) const
    {
        const auto &types = module->types();
        const auto type = std::find_if(types.begin(), types.end(),
                                       [&](const auto &a_type) { return a_type.typeId == a_typeId; });
        return type == types.end() ? nullptr : &*type;
    }

    /// @brief 既定値を補完し、型不一致や未知 Property を実行前に検出する
    Result<ScriptDescriptor> resolve(const ScriptDescriptor &a_descriptor) const
    {
        return resolve_script_descriptor(a_descriptor, find_type(a_descriptor.typeId), ScriptPropertyScope::All);
    }
    /// @brief 現行 ABI では Callback として通知する。失敗でも再通知せず後始末に進める状態を先に確定する
    Result<void> transition_active(Record &a_record, World &a_world, bool a_isActive)
    {
        const auto &api = module->api();
        if (api.abiVersion <= CUE_SCRIPT_ABI_VERSION_10)
        {
            auto changed = checked(api.set_active(api.context, a_record.token, a_isActive ? 1u : 0u));
            if (changed.has_value())
            {
                a_record.isActive = a_isActive;
            }
            return changed;
        }

        a_record.isActive = a_isActive;
        CallbackScope scope(*this, a_world, a_record);
        const auto transition = a_isActive ? api.enable : api.disable;
        return checked_callback(transition(api.context, a_record.token, &engine, entity(a_record.entity)));
    }

    /// @brief 破棄予約と無効化のどちらでも、以後の Script 更新を止める
    [[nodiscard]] static Result<bool> can_update_entity(World &a_world, EntityHandle a_entity)
    {
        auto alive = a_world.is_alive(a_entity);
        if (!alive.has_value() || !*alive.try_value())
        {
            return alive;
        }
        return a_world.is_active(a_entity);
    }

    /// @brief Script 中に無効になった Instance の要求を、次の Scene 公開境界より前に回収する
    Result<void> deactivate_changed_entities(World &a_world)
    {
        if (module->api().abiVersion <= CUE_SCRIPT_ABI_VERSION_11)
        {
            return Result<void>::success();
        }
        if (!didChangeEntities)
        {
            return Result<void>::success();
        }
        CUE_PROFILE_ZONE(disableChanged, "ScriptSystem.DeactivateChanged");
        // 次の Tick までに元の有効状態へ戻る場合も on_enable を省略しない
        needsSchedule = true;
        // Disable の実行中に別の Entity を無効化した場合も、同じ更新内で処理する
        while (std::exchange(didChangeEntities, false))
        {
            for (auto &record : records)
            {
                if (!record.isActive)
                {
                    continue;
                }
                auto active = can_update_entity(a_world, record.entity);
                if (auto *error = active.try_error())
                {
                    return Result<void>::failure(std::move(*error));
                }
                if (!*active.try_value())
                {
                    auto disabled = transition_active(record, a_world, false);
                    if (!disabled.has_value())
                    {
                        return disabled;
                    }
                }
            }
        }
        return Result<void>::success();
    }

    /// @brief 失敗しても Disable、Stop、破棄を順に試み、同じ Callback を再実行しない
    Result<void> release(Record &a_record, World &a_world)
    {
        if (!a_record.token)
        {
            // 返却確定時に破棄済み。次の実行リスト再構築や World 停止時には再通知しない
            return Result<void>::success();
        }
        std::optional<Error> failure;
        const auto &api = module->api();
        if (a_record.isActive && api.abiVersion > CUE_SCRIPT_ABI_VERSION_10)
        {
            auto disabled = transition_active(a_record, a_world, false);
            if (!disabled.has_value())
            {
                failure = std::move(*disabled.try_error());
            }
        }
        CallbackScope scope(*this, a_world, a_record);
        if (a_record.hasStarted && !a_record.hasStopped)
        {
            a_record.hasStopped = true;
            auto stopped = checked_callback(api.stop(api.context, a_record.token, &engine, entity(a_record.entity)));
            if (!stopped.has_value() && !failure)
            {
                failure = std::move(*stopped.try_error());
            }
        }
        if (a_record.token)
        {
            auto destroyed = checked(api.destroy(api.context, a_record.token));
            if (destroyed.has_value())
            {
                a_record.token = 0;
            }
            else
            {
                module->retain_until_process_exit();
            }
            if (!destroyed.has_value() && !failure)
            {
                failure = *destroyed.try_error();
            }
        }
        return failure ? Result<void>::failure(*failure) : Result<void>::success();
    }
    /// @brief 構造変更、世代、設定の差し替え、有効状態だけを比較し、通常 Tick は型・設定の再解決を省く
    Result<bool> schedule_changed(World &a_world) const
    {
        CUE_PROFILE_ZONE(compare, "ScriptSystem.CheckSchedule");
        std::size_t index = 0;
        bool changed = false;
        auto checkedBindings = a_world.for_each_present<const ScriptComponent>(
            [&](EntityHandle a_entity, const ScriptComponent &a_component) -> Result<void>
            {
                if (changed || a_component.scripts().empty())
                {
                    return Result<void>::success();
                }
                if (index == bindings.size() || bindings[index].entity != a_entity ||
                    bindings[index].scripts != a_component.m_scripts)
                {
                    changed = true;
                    return Result<void>::success();
                }
                auto active = a_world.is_active(a_entity);
                if (!active.has_value())
                {
                    return Result<void>::failure(*active.try_error());
                }
                changed = bindings[index++].isActive != (*active.try_value() && a_component.is_active());
                return Result<void>::success();
            });
        if (!checkedBindings.has_value())
        {
            return Result<bool>::failure(*checkedBindings.try_error());
        }
        return Result<bool>::success(changed || index != bindings.size());
    }

    /// @brief Component の借用を終えてから Game を呼ぶため、所有 Snapshot を先に構築する
    Result<std::pmr::vector<Desired>> desired(World &a_world)
    try
    {
        std::pmr::vector<Desired> result(cpu_memory_resource(CpuMemoryUse::Script));
        result.reserve(records.size());
        std::vector<ScriptBindingInput> inputs;
        const auto workers = bindingJobs ? bindingJobs->worker_count() : 0u;
        auto collected = a_world.for_each_present<const ScriptComponent>(
            [&](EntityHandle a_handle, const ScriptComponent &a_component) -> Result<void>
            {
                if (a_component.scripts().empty())
                {
                    return Result<void>::success();
                }
                auto active = a_world.is_active(a_handle);
                if (!active.has_value())
                {
                    return Result<void>::failure(*active.try_error());
                }
                bindings.push_back({a_handle, *active.try_value() && a_component.is_active(), a_component.m_scripts});
                for (const auto &script : a_component.scripts())
                {
                    const bool enabled = bindings.back().isActive && script.isEnabled;
                    if (workers)
                    {
                        // bindings が不変の保存値を、module が型定義を全 Job の回収まで所有する
                        inputs.push_back({&script, find_type(script.typeId)});
                        result.push_back({a_handle, {}, enabled});
                        continue;
                    }
                    auto resolved = resolve(script);
                    if (!resolved.has_value())
                    {
                        return Result<void>::failure(*resolved.try_error());
                    }
                    result.push_back({a_handle, resolved.take_value(), enabled});
                }
                return Result<void>::success();
            });
        if (!collected.has_value())
        {
            return Result<std::pmr::vector<Desired>>::failure(*collected.try_error());
        }
        if (!inputs.empty())
        {
            // ECS の走査が終了したので独立した範囲を投入できる。反映と DLL 呼出しは Owner 上の割当順を保つ
            std::vector<ScriptBindingJob> plan;
            const auto count = 1 + (inputs.size() - 1) / workers;
            for (std::size_t first = 0; first < inputs.size(); first += count)
            {
                plan.push_back({first, first, (std::min)(count, inputs.size() - first), {}});
            }
            auto resolved = resolve_script_bindings(inputs, plan, bindingJobs);
            if (!resolved.has_value())
            {
                return Result<std::pmr::vector<Desired>>::failure(std::move(*resolved.try_error()));
            }
            for (std::size_t index = 0; index < result.size(); ++index)
            {
                result[index].descriptor = std::move((*resolved.try_value())[index]);
            }
        }
        return Result<std::pmr::vector<Desired>>::success(std::move(result));
    }
    catch (const std::bad_alloc &)
    {
        return Result<std::pmr::vector<Desired>>::failure({ErrorCategory::PlatformFailure, "ScriptSystem.snapshot"});
    }
    /// @brief 旧 Instance の現在値を DLL 境界で直ちに複写する。非永続項目や新規割当には触れない
    Result<void> restore_properties(const Record &a_record) const
    {
        const auto previous =
            std::ranges::find_if(restoringFrom->records,
                                 [&](const auto &a_previous)
                                 {
                                     return a_previous.entity == a_record.entity &&
                                            a_previous.descriptor.instanceId == a_record.descriptor.instanceId &&
                                            a_previous.descriptor.typeId == a_record.descriptor.typeId;
                                 });
        if (previous == restoringFrom->records.end())
            return Result<void>::success();
        const auto *type = find_type(a_record.descriptor.typeId);
        const auto *oldType = restoringFrom->find_type(a_record.descriptor.typeId);
        const auto &source = restoringFrom->module->api();
        for (std::uint32_t i = 0; i < oldType->properties.size(); ++i)
        {
            const auto &field = oldType->properties[i];
            if (!field.access.isPersistent)
                continue;
            const auto *target = type->find_property(field.propertyId);
            if (!source.read_property || !target || !target->access.isPersistent || target->kind != field.kind ||
                target->assetKind != field.assetKind)
                return Result<void>::failure(
                    {ErrorCategory::InvalidState, "Script.reload.incompatible:" + field.propertyId});
            CueScriptPropertyValue scalar{};
            CueScriptPropertyData data{};
            auto read = checked(source.read_property(source.context, previous->token, i, &scalar, &data));
            if (!read.has_value())
                return read;
            if (scalar.kind != static_cast<std::uint32_t>(field.kind) || scalar.boolean > 1 ||
                data.text.size > k_maxScriptPropertyTextBytes || (data.text.size && !data.text.data))
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.reload.property"});
            ScriptPropertyValue value{field.propertyId, field.kind, scalar.number, scalar.boolean != 0};
            if (data.text.size)
                value.text.assign(data.text.data, data.text.size);
            std::copy(std::begin(data.vector), std::end(data.vector), value.vector.begin());
            if (!script_property_accepts(*target, value))
                return Result<void>::failure(
                    {ErrorCategory::InvalidArgument, "Script.reload.value:" + field.propertyId});
            auto restored = set_module_property(module->api(), a_record.token, value);
            if (!restored.has_value())
                return restored;
        }
        return Result<void>::success();
    }

    /// @brief 割当を照合し、全 Instance の Start 成功を確定してから有効化 Callback を呼ぶ
    Result<void> reconcile(World &a_world, std::pmr::vector<Desired> &a_desired)
    {
        const auto &api = module->api();
        const bool hasLifecycleHooks = api.abiVersion > CUE_SCRIPT_ABI_VERSION_10;
        // ABI Token を作る前に配列を確保し、確保失敗で所有 Token を失わない
        try
        {
            records.reserve(records.size() + a_desired.size());
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "ScriptSystem.records"});
        }
        std::optional<Error> failure;
        std::size_t retained = 0;
        for (std::size_t index = records.size(); index > 0; --index)
        {
            auto &record = records[index - 1];
            const auto matches = [&](const Desired &a_value)
            {
                return a_value.entity == record.entity &&
                       a_value.descriptor.instanceId == record.descriptor.instanceId &&
                       a_value.descriptor.typeId == record.descriptor.typeId;
            };
            // 通常 Tick は同じ位置だけ比較する。順序変更時は Slot 索引で同じ Entity の候補に絞る
            Desired *found = nullptr;
            if (index <= a_desired.size() && matches(a_desired[index - 1]))
            {
                found = &a_desired[index - 1];
            }
            else
            {
                auto candidate = std::ranges::lower_bound(a_desired, record.entity.index, {},
                    [](const Desired &a_item) { return a_item.entity.index; });
                for (; candidate != a_desired.end() && candidate->entity.index == record.entity.index; ++candidate)
                {
                    if (matches(*candidate))
                    {
                        found = &*candidate;
                        break;
                    }
                }
            }
            if (!found)
            {
                auto removed = release(record, a_world);
                records.erase(records.begin() + static_cast<std::ptrdiff_t>(index - 1));
                if (!removed.has_value() && !failure)
                {
                    failure = std::move(*removed.try_error());
                }
                continue;
            }
            // 逆順なら後で先頭側を erase しても、末尾からの順位は変化しない
            found->reverseRank = ++retained;
            if (record.isActive != found->isActive && (!hasLifecycleHooks || !found->isActive))
            {
                // 現行 ABI の有効化は後段に揃え、先に無効になった購読者への配送を止める
                auto changed = transition_active(record, a_world, found->isActive);
                if (!changed.has_value() && !failure)
                {
                    failure = std::move(*changed.try_error());
                }
            }
        }
        if (failure)
        {
            return Result<void>::failure(std::move(*failure));
        }

        // 追加の割当が失敗して Token が取り残されないよう、保留情報は確保済みの Desired に置く
        bool hasPendingEnable = false;
        for (auto &desired : a_desired)
        {
            // 先行する start から親子まとめて返却された場合は、後続の生成と開始を取り消す
            if (a_world.has_pending_pool_returns() && a_world.was_returned(desired.entity))
            {
                desired.isActive = false;
                continue;
            }
            const bool isNew = desired.reverseRank == 0;
            Record *record = isNew ? nullptr : &records[retained - desired.reverseRank];
            if (isNew)
            {
                Record candidate{desired.entity, desired.descriptor};
                const auto scene = a_world.scene_instance(desired.entity);
                if (const auto *handle = scene.try_value())
                {
                    candidate.scene = *handle;
                }
                const auto &types = module->types();
                const auto type = std::find_if(types.begin(), types.end(), [&](const auto &a_type)
                                               { return a_type.typeId == desired.descriptor.typeId; });
                auto created = checked(
                    api.create(api.context, static_cast<std::uint32_t>(type - types.begin()), &candidate.token));
                if (!created.has_value())
                {
                    if (candidate.token)
                    {
                        auto cleanup = api.destroy(api.context, candidate.token);
                        (void)cleanup;
                    }
                    return created;
                }
                if (!candidate.token)
                {
                    return Result<void>::failure({ErrorCategory::Fatal, "Script.create.invalid_token"});
                }
                records.push_back(std::move(candidate));
                record = &records.back();
                if (api.abiVersion > CUE_SCRIPT_ABI_VERSION_28)
                {
                    auto queried = checked(api.callback_mask(api.context, record->token, &record->callbacks));
                    if (!queried.has_value())
                    {
                        return queried;
                    }
                    if ((record->callbacks & ~static_cast<std::uint32_t>(CUE_SCRIPT_ALL_CALLBACKS)) != 0)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.callback_mask.value"});
                    }
                }
            }
            desired.record = record;
            if (isNew || record->descriptor.properties != desired.descriptor.properties)
            {
                for (const auto &property : desired.descriptor.properties)
                {
                    // create は既定値を適用済み。初回は上書きが必要な設定だけを渡す
                    if (isNew)
                    {
                        const auto &types = module->types();
                        const auto type = std::find_if(types.begin(), types.end(), [&](const auto &a_type)
                                                       { return a_type.typeId == desired.descriptor.typeId; });
                        const auto initial =
                            std::find_if(type->properties.begin(), type->properties.end(), [&](const auto &a_property)
                                         { return a_property.propertyId == property.propertyId; });
                        if (property == initial->default_value())
                        {
                            continue;
                        }
                    }
                    auto set = set_module_property(api, record->token, property);
                    if (!set.has_value())
                    {
                        return set;
                    }
                }
                record->descriptor = desired.descriptor;
            }
            if (restoringFrom && isNew)
            {
                auto restored = restore_properties(*record);
                if (!restored.has_value())
                    return restored;
            }
            if (desired.isActive && !record->hasStarted)
            {
                if (!hasLifecycleHooks && !record->isActive)
                {
                    auto changed = transition_active(*record, a_world, true);
                    if (!changed.has_value())
                    {
                        return changed;
                    }
                }
                record->hasStarted = true;
                CallbackScope scope(*this, a_world, *record);
                auto started = checked_callback(api.start(api.context, record->token, &engine, entity(record->entity)));
                if (!started.has_value())
                {
                    return started;
                }
                record->isReady = true;
            }
            if (hasLifecycleHooks && desired.isActive && !record->isActive)
            {
                desired.needsEnable = true;
                hasPendingEnable = true;
            }
        }
        if (!hasPendingEnable)
        {
            return Result<void>::success();
        }
        for (const auto &desired : a_desired)
        {
            if (!desired.needsEnable)
            {
                continue;
            }
            auto *record = desired.record;
            // start で要求した処理は、Enable に入る前に無効化された場合も回収する
            if (didChangeEntities || a_world.has_pending_pool_returns())
            {
                auto active = can_update_entity(a_world, record->entity);
                if (!active.has_value())
                {
                    return Result<void>::failure(*active.try_error());
                }
                if (!*active.try_value())
                {
                    if (api.abiVersion > CUE_SCRIPT_ABI_VERSION_11)
                    {
                        auto disabled = transition_active(*record, a_world, false);
                        if (!disabled.has_value())
                        {
                            return disabled;
                        }
                    }
                    continue;
                }
            }
            auto enabled = transition_active(*record, a_world, true);
            if (!enabled.has_value())
            {
                return enabled;
            }
        }
        return Result<void>::success();
    }

    /// @brief 通常更新では同じ実行リストを使い、構成変更時だけ設定の解決と寿命の照合を行う
    Result<void> refresh_schedule(World &a_world)
    try
    {
        if (!needsSchedule)
        {
            auto changed = schedule_changed(a_world);
            if (!changed.has_value())
            {
                return Result<void>::failure(*changed.try_error());
            }
            if (!*changed.try_value())
            {
                return Result<void>::success();
            }
        }
        CUE_PROFILE_ZONE(rebuild, "ScriptSystem.RebuildSchedule");
        needsSchedule = true;
        bindings.clear();
        schedule.clear();
        scheduledCallbacks = 0;
        auto entries = desired(a_world);
        if (!entries.has_value())
        {
            return Result<void>::failure(*entries.try_error());
        }
        schedule.reserve(entries.try_value()->size());
        auto reconciled = reconcile(a_world, *entries.try_value());
        if (!reconciled.has_value())
        {
            return reconciled;
        }
        for (const auto &entry : *entries.try_value())
        {
            if (entry.isActive && entry.record->isActive && entry.record->callbacks)
            {
                schedule.push_back(entry.record);
                scheduledCallbacks |= entry.record->callbacks;
            }
        }
        needsSchedule = false;
        ++scheduleBuilds;
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "ScriptSystem.schedule"});
    }

    /// @brief 同じ Tick 内の無効化・破棄予約を後続の処理へ反映する
    Result<void> dispatch_phase(World &a_world, std::uint32_t a_phase, bool a_value = false)
    {
        if (!(scheduledCallbacks & a_phase))
        {
            return Result<void>::success();
        }
        const auto &api = module->api();
        for (const auto *record : schedule)
        {
            if (!record->isActive || !(record->callbacks & a_phase))
            {
                continue;
            }
            // 物理や他の System が変更した Entity も LateUpdate の前に再検証する
            if (didChangeEntities || a_phase == CUE_SCRIPT_LATE_UPDATE || a_world.has_pending_pool_returns())
            {
                auto active = can_update_entity(a_world, record->entity);
                if (!active.has_value())
                {
                    return Result<void>::failure(*active.try_error());
                }
                if (!*active.try_value())
                {
                    continue;
                }
            }
            CallbackScope scope(*this, a_world, *record, true);
            const auto invoked = [&]
            {
                if (a_phase == CUE_SCRIPT_UPDATE)
                {
                    CUE_PROFILE_ZONE(updateCallback, "Script.UpdateCallback");
                    return api.update(api.context, record->token, &engine, entity(record->entity), lastUpdate);
                }
                return api.phase(api.context, record->token, &engine, entity(record->entity), lastUpdate, a_phase,
                                 a_value ? 1u : 0u);
            }();
            auto result = checked_callback(invoked);
            if (!result.has_value())
            {
                return result;
            }
        }
        return Result<void>::success();
    }
};

ScriptSystem::ScriptSystem(CreateToken, std::unique_ptr<State> a_state) noexcept : m_state(std::move(a_state))
{
}
ScriptSystem::~ScriptSystem()
{
    // World の通常停止は stop を含む。異常経路でも Module より先に残存 Token を回収する
    const auto &api = m_state->module->api();
    for (auto &record : m_state->records)
    {
        if (record.token)
        {
            auto destroyed = api.destroy(api.context, record.token);
            if (destroyed.code != 0)
            {
                m_state->module->retain_until_process_exit();
            }
        }
    }
}
Result<std::unique_ptr<ScriptSystem>> ScriptSystem::create(std::unique_ptr<RuntimeGameModule> a_module,
                                                          scriptDiagnosticCallback a_report,
                                                          ResourceManager *a_assets, ScriptSceneServices a_scenes,
                                                          InputActionMap a_inputActions, ScriptAudioServices a_audio,
                                                          ScriptDisplayState *a_display,
                                                          std::unique_ptr<IScriptSaveStorage> a_saves,
                                                          JobSystem *a_bindingJobs)
{
    using SystemResult = Result<std::unique_ptr<ScriptSystem>>;
    try
    {
        if (!a_module)
        {
            return SystemResult::failure({ErrorCategory::InvalidArgument, "ScriptSystem.module"});
        }
        auto owner = a_module->check_owner();
        if (!owner.has_value())
        {
            return SystemResult::failure(*owner.try_error());
        }
        auto state = std::make_unique<State>();
        state->module = std::move(a_module);
        state->bindingJobs = a_bindingJobs;
        state->reportCallback = std::move(a_report);
        state->assets = a_assets;
        state->sceneServices = std::move(a_scenes);
        state->defaultInputActions = a_inputActions;
        state->inputActions = std::move(a_inputActions);
        state->audioServices = std::move(a_audio);
        state->display = a_display;
        state->saves = std::move(a_saves);
        const auto version = state->module->api().abiVersion;
        auto apiSize = sizeof(CueScriptEngineApi);
        if (version == CUE_SCRIPT_ABI_VERSION_2)
        {
            apiSize = offsetof(CueScriptEngineApi, change_transform);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_3)
        {
            apiSize = offsetof(CueScriptEngineApi, request_asset);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_4)
        {
            apiSize = offsetof(CueScriptEngineApi, set_base_color_texture);
        }
        else if (version <= CUE_SCRIPT_ABI_VERSION_6)
        {
            apiSize = offsetof(CueScriptEngineApi, prefetch_asset);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_7)
        {
            apiSize = offsetof(CueScriptEngineApi, read_input);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_8)
        {
            apiSize = offsetof(CueScriptEngineApi, set_main_camera);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_9)
        {
            apiSize = offsetof(CueScriptEngineApi, read_input_action);
        }
        else if (version <= CUE_SCRIPT_ABI_VERSION_11)
        {
            apiSize = offsetof(CueScriptEngineApi, get_active);
        }
        else if (version <= CUE_SCRIPT_ABI_VERSION_13)
        {
            apiSize = offsetof(CueScriptEngineApi, read_table_row);
        }
        else if (version <= CUE_SCRIPT_ABI_VERSION_15)
        {
            apiSize = offsetof(CueScriptEngineApi, read_table_row_v2);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_16)
        {
            apiSize = offsetof(CueScriptEngineApi, play_sound);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_17)
        {
            apiSize = offsetof(CueScriptEngineApi, raycast);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_18)
        {
            apiSize = offsetof(CueScriptEngineApi, set_animation_speed);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_19)
        {
            apiSize = offsetof(CueScriptEngineApi, get_display_settings);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_20)
        {
            apiSize = offsetof(CueScriptEngineApi, get_hardware_status);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_21)
        {
            apiSize = offsetof(CueScriptEngineApi, control_effect);
        }
        else if (version <= CUE_SCRIPT_ABI_VERSION_23)
        {
            // ABI 23 の変更は Module 側だけで、Engine 側の長さは 22 と同じ
            apiSize = offsetof(CueScriptEngineApi, list_save_slots);
        }
        else if (version <= CUE_SCRIPT_ABI_VERSION_25)
        {
            // ABI 24 と 25 の末尾は同じ。新しい操作を後方に追加しても旧 DLL が要求する長さを保つ
            apiSize = offsetof(CueScriptEngineApi, remove_slot) + sizeof(CueScriptEngineApi::remove_slot);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_26)
        {
            // 26 の DLL は visual_asset までの関数テーブルを要求する
            apiSize = offsetof(CueScriptEngineApi, set_animation_parameter);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_27)
        {
            apiSize = offsetof(CueScriptEngineApi, report_instance);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_28)
        {
            apiSize = offsetof(CueScriptEngineApi, create_object);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_29)
        {
            apiSize = offsetof(CueScriptEngineApi, draw_ui);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_30)
        {
            apiSize = offsetof(CueScriptEngineApi, draw_polygon);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_31)
        {
            apiSize = offsetof(CueScriptEngineApi, set_material_parameter);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_32)
        {
            apiSize = offsetof(CueScriptEngineApi, get_spline);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_33)
        {
            apiSize = offsetof(CueScriptEngineApi, travel_spline);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_34)
        {
            apiSize = offsetof(CueScriptEngineApi, screen_point_to_ray);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_35)
        {
            apiSize = offsetof(CueScriptEngineApi, blend_main_camera);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_36)
        {
            apiSize = offsetof(CueScriptEngineApi, play_camera_shake);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_37)
        {
            apiSize = offsetof(CueScriptEngineApi, play_entity_sound);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_38)
        {
            apiSize = offsetof(CueScriptEngineApi, prepare_pool);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_39)
        {
            apiSize = offsetof(CueScriptEngineApi, timeline);
        }
        state->engine = {version,
                         static_cast<std::uint32_t>(apiSize),
                         state.get(),
                         State::is_alive,
                         State::get_transform,
                         State::set_transform,
                         State::find_by_name,
                         State::report,
                         State::get_camera,
                         State::get_mesh_renderer,
                         State::find_script,
                         State::get_scene_instance,
                         State::change_transform,
                         State::request_asset,
                         State::asset_status,
                         State::cancel_asset,
                         State::release_asset,
                         State::set_base_color_texture,
                         State::prefetch_asset,
                         State::read_input,
                         State::set_main_camera,
                         State::get_main_camera,
                         State::set_camera,
                         State::find_by_id,
                         State::set_active,
                         State::destroy_entity,
                         State::set_parent,
                         State::get_parent,
                         State::get_world_transform,
                         State::set_base_color,
                         State::set_material,
                         State::request_scene,
                         State::scene_load_status,
                         State::loaded_scene,
                         State::cancel_scene_load,
                         State::unload_scene,
                         State::read_input_action,
                         State::rebind_input_action,
                         State::get_active,
                         State::read_table_row,
                         State::read_table_row_v2,
                         State::game_ui,
                         State::play_sound,
                         State::set_audio_volume,
                         State::raycast,
                         State::add_force,
                         State::add_impulse,
                         State::get_ui_value,
                         State::set_ui_value,
                         State::play_animation,
                         State::set_animation_playing,
                         State::seek_animation,
                         State::read_gamepads,
                         State::set_animation_speed,
                         State::physics_cast,
                         State::overlap_box,
                         State::get_display_settings,
                         State::set_display_settings,
                         State::get_hardware_status,
                         State::control_effect,
                         State::list_save_slots,
                         State::load_slot,
                         State::save_slot,
                         State::remove_slot,
                         State::read_pointer,
                         State::input_profile,
                         State::set_ui_text,
                         State::navigation,
                         State::control_audio_source,
                         State::set_visual,
                         State::visual_asset,
                         State::set_animation_parameter,
                         State::report_instance,
                         State::create_object,
                         State::change_component,
                         nullptr,
                         State::draw_ui,
                         State::styled_ui,
                         State::draw_polygon,
                         State::draw_image,
                         State::set_material_parameter,
                         State::get_spline,
                         State::sample_spline,
                         State::travel_spline,
                         State::screen_point_to_ray,
                         State::world_to_screen_point,
                         State::blend_main_camera,
                         State::play_camera_shake,
                         State::stop_camera_shake,
                         State::play_entity_sound,
                         State::prepare_pool,
                         State::pool_info,
                         State::acquire_pool,
                         State::return_to_pool,
                         State::timeline};
#if defined(CUE_PROFILE_ZONES)
        state->engine.script_profile = State::profile;
#endif
        return SystemResult::success(std::make_unique<ScriptSystem>(CreateToken{}, std::move(state)));
    }
    catch (...)
    {
        return SystemResult::failure({ErrorCategory::Fatal, "ScriptSystem.create.exception"});
    }
}
Result<void> ScriptSystem::validate_scene(const Scene &a_scene) const
{
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
    {
        return owner;
    }
    for (const auto &object : a_scene.descriptor().objects)
    {
        for (const auto &descriptor : object.scripts)
        {
            auto validated = m_state->resolve(descriptor);
            if (!validated.has_value())
            {
                return Result<void>::failure(*validated.try_error());
            }
        }
    }
    return Result<void>::success();
}

Result<void> ScriptSystem::reload(World &a_world, std::unique_ptr<RuntimeGameModule> a_module)
{
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
        return owner;
    if (!a_module || !a_module->check_owner().has_value() || m_state->world != &a_world || !m_state->isRunning ||
        m_state->isBusy || m_state->module->api().abiVersion <= CUE_SCRIPT_ABI_VERSION_28 ||
        a_module->api().abiVersion != m_state->module->api().abiVersion ||
        m_state->module->api().context == a_module->api().context)
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.reload.lifecycle"});

    ScopedFlag busy(m_state->isBusy);
    auto created = create(
        std::move(a_module), [](const ScriptDiagnostic &) {}, nullptr, {}, {}, {}, nullptr, {}, m_state->bindingJobs);
    if (!created.has_value())
        return Result<void>::failure(*created.try_error());
    auto candidate = created.take_value();
    auto &next = *candidate->m_state;
    next.restoringFrom = m_state.get();
    // 失敗時は候補、成功時は交換済みの旧 Instance を停止してから DLL を解放する
    struct Cleanup final
    {
        ScriptSystem &system;
        ScriptSystem &host;
        World &world;
        /// @brief 一度でも開始した候補は破棄前に必ず停止し、購読を解放する
        ~Cleanup() noexcept
        {
            try
            {
                auto stopped = system.shutdown(world);
                if (!stopped.has_value())
                    host.warn(stopped.try_error()->operation);
            }
            catch (...)
            {
                host.warn("Script.reload.cleanup_exception");
            }
        }
    } cleanup{*candidate, *this, a_world};
    try
    {
        auto initialized = candidate->initialize(a_world);
        if (next.blockedReloadCall)
        {
            // エラーを Script 自身が無視しても、一部しか初期化できなかった候補を採用しない
            std::string reason = "Script.reload.initialization_api_unavailable: Stop Play before rebuilding.";
            if (!initialized.has_value())
                reason += " " + initialized.try_error()->operation;
            return Result<void>::failure({ErrorCategory::InvalidState, std::move(reason)});
        }
        if (!initialized.has_value())
            return initialized;
        // 購読の再構築中に Start / OnEnable が変更した永続値も元の現在値に戻す
        for (const auto &record : next.records)
        {
            if (!record.hasStarted)
                continue;
            auto restored = next.restore_properties(record);
            if (!restored.has_value())
                return restored;
        }
        // 旧世代が持つ未完了要求だけを返却する。公開済み Scene の再読込や破棄は行わない
        next.sceneServices.status = m_state->sceneServices.status;
        next.sceneServices.cancel = m_state->sceneServices.cancel;
        next.sceneServices.ownsRequest = m_state->sceneServices.ownsRequest;
        next.assetScopes.swap(m_state->assetScopes);
        // レコードを指す実行リストも一緒に交換する。Host の入力、保存先、Job 設定はそのまま使う
        m_state->module.swap(next.module);
        m_state->records.swap(next.records);
        m_state->schedule.swap(next.schedule);
        m_state->bindings.swap(next.bindings);
        std::swap(m_state->scheduledCallbacks, next.scheduledCallbacks);
        m_state->needsSchedule = next.needsSchedule;
        ++m_state->scheduleBuilds;
        m_state->pressedGameUi.reset();
        m_state->gameUi.clear();
        m_state->gameUiShapes.clear();
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Script.reload.exception"});
    }
}

Result<void> ScriptSystem::initialize(World &a_world)
{
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
    {
        return owner;
    }
    if (m_state->world || m_state->isBusy)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.initialize.lifecycle"});
    }
    ScopedFlag busy(m_state->isBusy);
    m_state->world = &a_world;
    m_state->isRunning = true;
    auto reconciled = m_state->refresh_schedule(a_world);
    return reconciled.has_value() ? m_state->deactivate_changed_entities(a_world) : std::move(reconciled);
}
void ScriptSystem::set_input_frame(const GameInputFrame &a_input, bool a_sceneUiConsumedLeft) noexcept
{
    m_state->input = a_input;
    m_state->sceneUiConsumedLeft = a_sceneUiConsumedLeft;
}

void ScriptSystem::set_physics_services(ScriptPhysicsServices a_physics) noexcept
{
    m_state->physicsServices = std::move(a_physics);
}

std::span<const GameUiWidget> ScriptSystem::game_ui() const noexcept
{
    return m_state->gameUi;
}

std::span<const GameUiShape> ScriptSystem::game_ui_shapes() const noexcept
{
    return m_state->gameUiShapes;
}

void ScriptSystem::set_game_ui_capacity(std::size_t a_count) noexcept
{
    m_state->gameUiCapacity = (std::min)(a_count, k_maxGameUiWidgets);
}

void ScriptSystem::warn(std::string_view a_message) const noexcept
{
    if (m_state->reportCallback)
    {
        try
        {
            m_state->reportCallback({1, a_message});
        }
        catch (...)
        {
            // 診断中の失敗を同じ診断先へ再配送しない
        }
    }
}

std::size_t ScriptSystem::skipped_game_ui() const noexcept
{
    return m_state->skippedGameUi;
}

Result<void> ScriptSystem::update(World &a_world, const WorldUpdateContext &a_context)
{
    CUE_PROFILE_ZONE(scriptUpdate, "ScriptSystem.Update");
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
    {
        return owner;
    }
    if (m_state->world != &a_world || !m_state->isRunning || m_state->isBusy)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.update.lifecycle"});
    }
    ScopedFlag busy(m_state->isBusy);
    m_state->didChangeEntities = false;
    const auto &api = m_state->module->api();
    if (api.abiVersion > CUE_SCRIPT_ABI_VERSION_24)
    {
        // 無効化で空いた 4 KiB の State Page を 1 更新で最大 4 MiB 返す。通常回収と破棄は対象外
        constexpr std::uint32_t k_returnPagesPerUpdate = 1024;
        CUE_PROFILE_ZONE(returnPages, "ScriptSystem.ReturnPages");
        api.begin_update(api.context, k_returnPagesPerUpdate);
    }
    m_state->begin_game_ui();
    m_state->lastUpdate = {a_context.deltaTime.count(), a_context.tick};
    m_state->animationTimeSeconds += (std::max)(std::chrono::duration<double>(a_context.deltaTime).count(), 0.0);
    const auto released = m_state->release_dead_scene_assets(a_world);
    if (!released.has_value())
    {
        return Result<void>::failure(*released.try_error());
    }
    auto reconciled = m_state->refresh_schedule(a_world);
    if (!reconciled.has_value())
    {
        return reconciled;
    }
    // 初回の入力は基準値。捕捉解除時は Focus(false) → Pause(true)、復帰時は逆順で通知する
    const bool focused = m_state->input.isCaptured;
    if (m_state->previousFocus && *m_state->previousFocus != focused)
    {
        auto first = m_state->dispatch_phase(a_world, focused ? CUE_SCRIPT_APPLICATION_PAUSE
                                                             : CUE_SCRIPT_APPLICATION_FOCUS, false);
        if (!first.has_value())
        {
            return first;
        }
        auto second = m_state->dispatch_phase(a_world, focused ? CUE_SCRIPT_APPLICATION_FOCUS
                                                              : CUE_SCRIPT_APPLICATION_PAUSE, true);
        if (!second.has_value())
        {
            return second;
        }
    }
    m_state->previousFocus = focused;
    auto fixed = m_state->dispatch_phase(a_world, CUE_SCRIPT_FIXED_UPDATE);
    if (!fixed.has_value())
    {
        return fixed;
    }
    CUE_PROFILE_ZONE(dispatchUpdates, "ScriptSystem.DispatchUpdates");
    auto result = m_state->dispatch_phase(a_world, CUE_SCRIPT_UPDATE);
    return result.has_value() ? m_state->deactivate_changed_entities(a_world) : std::move(result);
}

Result<void> ScriptSystem::on_pool_returns(World &a_world)
{
    if (!m_state->isRunning || m_state->world != &a_world || m_state->isBusy)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.pool_returns.lifecycle"});
    }
    ScopedFlag busy(m_state->isBusy);
    std::optional<Error> failure;
    for (auto it = m_state->records.rbegin(); it != m_state->records.rend(); ++it)
    {
        if (!it->token || !a_world.was_returned(it->entity))
        {
            continue;
        }
        // 実行リストは Record を借用する。次の再構築まで位置を保ち、Token と購読だけを先に破棄する
        m_state->needsSchedule = true;
        auto stopped = m_state->release(*it, a_world);
        it->isReady = false;
        it->isActive = false;
        if (!stopped.has_value() && !failure)
        {
            failure = std::move(*stopped.try_error());
        }
    }
    auto cleared = m_state->release_dead_scene_assets(a_world);
    return failure ? Result<void>::failure(std::move(*failure)) : std::move(cleared);
}

std::uint64_t ScriptSystem::schedule_builds() const noexcept
{
    return m_state->scheduleBuilds;
}

void ScriptSystem::invalidate_schedule() noexcept
{
    m_state->needsSchedule = true;
}

Result<void> ScriptSystem::dispatch_late_update(World &a_world)
{
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
    {
        return owner;
    }
    if (m_state->world != &a_world || !m_state->isRunning || m_state->isBusy ||
        m_state->lastLateTick == m_state->lastUpdate.tick)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.late_update.lifecycle"});
    }
    ScopedFlag busy(m_state->isBusy);
    m_state->lastLateTick = m_state->lastUpdate.tick;
    auto result = m_state->dispatch_phase(a_world, CUE_SCRIPT_LATE_UPDATE);
    return result.has_value() ? m_state->deactivate_changed_entities(a_world) : std::move(result);
}

Result<void> ScriptSystem::dispatch_animation_event(World &a_world, EntityHandle a_receiver,
                                                     std::uint32_t a_clip, std::uint32_t a_eventId)
{
    return dispatch_playback_event(a_world, a_receiver, a_clip, a_eventId, false);
}

Result<void> ScriptSystem::dispatch_effect_event(World &a_world, EntityHandle a_receiver, EffectEvent a_reason)
{
    return dispatch_playback_event(a_world, a_receiver, 0, static_cast<std::uint32_t>(a_reason), true);
}

Result<void> ScriptSystem::dispatch_timeline_event(World &a_world, SceneInstanceHandle a_owner,
                                                   const CueScriptTimelineEvent &a_event)
{
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
    {
        return owner;
    }
    if (m_state->world != &a_world || !m_state->isRunning || m_state->isBusy)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.timeline_event.lifecycle"});
    }
    const auto &api = m_state->module->api();
    if (api.abiVersion <= CUE_SCRIPT_ABI_VERSION_40 || !(m_state->scheduledCallbacks & CUE_SCRIPT_TIMELINE))
    {
        return Result<void>::success();
    }
    ScopedFlag busy(m_state->isBusy);
    // Script の生成順に依存せず、同じ Tick の Update と同じ割当順に送る
    for (const auto *receiver : m_state->schedule)
    {
        const auto &record = *receiver;
        // 同じ Scene ファイルが複数回読み込まれても、発行元の実体にだけ順番に通知する
        if (record.scene != a_owner || !record.isActive || !record.isReady || !(record.callbacks & CUE_SCRIPT_TIMELINE))
        {
            continue;
        }
        auto active = State::can_update_entity(a_world, record.entity);
        if (!active.has_value())
        {
            return Result<void>::failure(*active.try_error());
        }
        if (!*active.try_value())
        {
            continue;
        }
        State::CallbackScope scope(*m_state, a_world, record, true);
        auto notified = m_state->checked_callback(api.timeline_event(
            api.context, record.token, &m_state->engine, entity(record.entity), m_state->lastUpdate, &a_event));
        if (!notified.has_value())
        {
            return notified;
        }
    }
    return m_state->deactivate_changed_entities(a_world);
}

Result<void> ScriptSystem::dispatch_playback_event(World &a_world, EntityHandle a_receiver, std::uint32_t a_clip,
                                                  std::uint32_t a_eventId, bool a_isEffect)
{
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
    {
        return owner;
    }
    if (m_state->world != &a_world || !m_state->isRunning || m_state->isBusy)
    {
        return Result<void>::failure({ErrorCategory::InvalidState,
            a_isEffect ? "ScriptSystem.effect_event.lifecycle" : "ScriptSystem.animation_event.lifecycle"});
    }
    const auto &api = m_state->module->api();
    if (api.abiVersion <= (a_isEffect ? CUE_SCRIPT_ABI_VERSION_25 : CUE_SCRIPT_ABI_VERSION_22))
    {
        return Result<void>::success();
    }
    ScopedFlag busy(m_state->isBusy);
    for (const auto &record : m_state->records)
    {
        if (record.entity != a_receiver || !record.isActive || !record.isReady ||
            !(record.callbacks & (a_isEffect ? CUE_SCRIPT_EFFECT : CUE_SCRIPT_ANIMATION)))
        {
            continue;
        }
        auto active = State::can_update_entity(a_world, a_receiver);
        if (!active.has_value())
        {
            return Result<void>::failure(*active.try_error());
        }
        if (!*active.try_value())
        {
            break;
        }
        State::CallbackScope scope(*m_state, a_world, record, true);
        auto notified = m_state->checked_callback(a_isEffect ?
            api.effect_event(api.context, record.token, &m_state->engine, entity(a_receiver),
                             m_state->lastUpdate, a_eventId) :
            api.animation_event(api.context, record.token, &m_state->engine, entity(a_receiver),
                                m_state->lastUpdate, a_clip, a_eventId));
        if (!notified.has_value())
        {
            return notified;
        }
    }
    return m_state->deactivate_changed_entities(a_world);
}

Result<void> ScriptSystem::dispatch_collision_events(World &a_world, std::span<const CollisionEvent> a_events)
{
    CUE_PROFILE_ZONE(zoneDispatchCollisionEvents, "ScriptSystem.DispatchCollisionEvents");
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
    {
        return owner;
    }
    if (m_state->world != &a_world || !m_state->isRunning || m_state->isBusy)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.collision.lifecycle"});
    }
    const auto &api = m_state->module->api();
    if (a_events.empty() || !(m_state->scheduledCallbacks & CUE_SCRIPT_COLLISION) ||
        api.abiVersion <= CUE_SCRIPT_ABI_VERSION_14)
    {
        return Result<void>::success();
    }
    ScopedFlag busy(m_state->isBusy);

    // 通知に関係する Entity だけ索引化して、接触ごとの全 Script 走査を避ける
    std::unordered_map<std::uint32_t, std::vector<const State::Record *>> receivers;
    for (const auto &event : a_events)
    {
        receivers.try_emplace(event.first.index);
        receivers.try_emplace(event.second.index);
    }
    for (const auto &record : m_state->records)
    {
        const auto receiver = receivers.find(record.entity.index);
        if (receiver != receivers.end() && record.isActive && record.isReady && (record.callbacks & CUE_SCRIPT_COLLISION))
        {
            receiver->second.push_back(&record);
        }
    }

    // 先行 Callback の無効化・破棄予約を後続へ反映し、相手の失効は Exit の参照で表す
    const auto dispatch = [&](EntityHandle a_receiver, EntityHandle a_other,
                              const CollisionEvent &a_event) -> Result<void>
    {
        for (const auto *record : receivers.at(a_receiver.index))
        {
            if (record->entity != a_receiver || a_world.was_returned(a_other))
            {
                continue;
            }
            auto active = State::can_update_entity(a_world, a_receiver);
            if (!active.has_value())
            {
                return Result<void>::failure(*active.try_error());
            }
            if (!*active.try_value())
            {
                break;
            }
            State::CallbackScope scope(*m_state, a_world, *record, true);
            const CueScriptCollisionEvent collision{entity(a_other), static_cast<std::uint32_t>(a_event.phase),
                                                    a_event.isTrigger ? 1u : 0u};
            auto notified = m_state->checked_callback(api.collision(api.context, record->token, &m_state->engine, entity(a_receiver),
                                                  m_state->lastUpdate, collision));
            if (!notified.has_value())
            {
                return notified;
            }
        }
        return Result<void>::success();
    };
    for (const auto &event : a_events)
    {
        auto first = dispatch(event.first, event.second, event);
        if (!first.has_value())
        {
            return first;
        }
        auto second = dispatch(event.second, event.first, event);
        if (!second.has_value())
        {
            return second;
        }
    }
    return m_state->deactivate_changed_entities(a_world);
}

Result<void> ScriptSystem::shutdown(World &a_world)
{
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
    {
        return owner;
    }
    if (m_state->world != &a_world || m_state->isBusy)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.shutdown.lifecycle"});
    }
    ScopedFlag busy(m_state->isBusy);
    m_state->isRunning = false;
    std::optional<Error> failure;
    for (auto iterator = m_state->records.rbegin(); iterator != m_state->records.rend(); ++iterator)
    {
        auto released = m_state->release(*iterator, a_world);
        if (!released.has_value() && !failure)
        {
            failure = *released.try_error();
        }
    }
    m_state->schedule.clear();
    m_state->bindings.clear();
    m_state->records.clear();
    m_state->assetScopes.clear();
    return failure ? Result<void>::failure(*failure) : Result<void>::success();
}
Result<void> ScriptSystem::set_property(World &a_world, EntityHandle a_entity, std::string_view a_instanceId,
                                        const ScriptPropertyValue &a_value, bool *a_startedSetter)
{
    if (a_startedSetter)
    {
        *a_startedSetter = false;
    }
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
    {
        return owner;
    }
    if (m_state->world != &a_world || !m_state->isRunning || m_state->isBusy)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.property.lifecycle"});
    }
    ScopedFlag busy(m_state->isBusy);
    auto component = a_world.get_component<ScriptComponent>(a_entity);
    if (!component.has_value())
    {
        return Result<void>::failure(*component.try_error());
    }
    auto scripts = (*component.try_value())->scripts();
    auto target = std::find_if(scripts.begin(), scripts.end(),
                               [&](const auto &a_script) { return a_script.instanceId == a_instanceId; });
    if (target == scripts.end())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "ScriptSystem.property.instance_missing"});
    }
    const auto *type = m_state->find_type(target->typeId);
    if (!type)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.type_missing:" + target->typeId});
    }
    auto edited = apply_script_property_edit(*target, *type, a_value);
    if (!edited.has_value())
    {
        return edited;
    }
    auto resolved = m_state->resolve(*target);
    if (!resolved.has_value())
    {
        return Result<void>::failure(*resolved.try_error());
    }
    // 受理済み設定だけを公開し、次の reconcile が同じ Setter を重複実行しないよう更新する
    const auto record =
        std::find_if(m_state->records.begin(), m_state->records.end(), [&](const auto &a_record)
                     { return a_record.entity == a_entity && a_record.descriptor.instanceId == a_instanceId; });
    if (record == m_state->records.end())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.property.not_instantiated"});
    }
    const auto &api = m_state->module->api();
    // DLL が明示する Setter 前の拒否以外は、失敗時に部分変更の可能性が残る
    if (a_startedSetter)
    {
        *a_startedSetter = true;
    }
    auto changed = set_module_property(api, record->token, a_value, a_startedSetter);
    if (!changed.has_value())
    {
        return changed;
    }
    auto stored = (*component.try_value())->set_scripts(std::move(scripts));
    if (!stored.has_value())
    {
        return stored;
    }
    record->descriptor = resolved.take_value();
    return Result<void>::success();
}
} // namespace cue
