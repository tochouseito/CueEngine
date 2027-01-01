#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string_view>
#include <vector>

#include <ECS/ECSManager.h>
#include <Foundation/DisplaySettings.h>
#include <Foundation/EffectEvent.h>
#include <Foundation/GameInput.h>
#include <Foundation/Hardware.h>
#include <RenderData/GameUi.h>
#include <Runtime/CollisionEvent.h>
#include <Runtime/Components/ScriptComponent.h>
#include <Runtime/ObjectPool.h>
#include <Runtime/PhysicsQuery.h>
#include <Runtime/WorldHandle.h>
#include <Runtime/WorldSystem.h>
#include <Script/InputActionMap.h>
#include <ScriptData/ScriptData.h>
#include <ScriptRuntime/ScriptModule.h>

namespace cue
{
class JobSystem;
class ResourceManager;
struct ModelAsset;
struct MaterialProgram;
class Scene;
class World;

/// @brief Host の診断配送先。World Owner 上で同期実行し、借用文字列を呼出し後に保持しない
using scriptDiagnosticCallback = std::function<void(const ScriptDiagnostic &)>;

/// @brief GameSession が所有する Scene 管理を World Owner 上の Script から借りる
struct ScriptSceneServices final
{
    std::function<Result<std::uint64_t>(SceneInstanceHandle, std::string_view)> request;
    std::function<Result<std::uint64_t>(SceneInstanceHandle, std::string_view)> requestPrefab;
    std::function<Result<std::uint32_t>(std::uint64_t)> status;
    std::function<Result<SceneInstanceHandle>(std::uint64_t)> instance;
    std::function<Result<void>(std::uint64_t)> cancel;
    std::function<Result<void>(SceneInstanceHandle)> unload;
    std::function<Result<void>(SceneInstanceHandle, std::shared_ptr<const struct MaterialResource>)> retainMaterial;
    // 起動時と追加 Scene の双方で、実際に描画する Effect 定義から入力名を照合する
    std::function<Result<void>(std::string_view, std::string_view)> validateEffectParameter;
    // 空 ID は取消。戻り値は以前の未完了要求を取り消したかどうか
    std::function<Result<bool>(EntityHandle, SceneInstanceHandle, std::string_view)> replaceEffect;
    // Model と Slot の交換要求を対象 Entity に紐付ける。借用文字列は呼び出し中のみ有効
    std::function<Result<std::uint32_t>(EntityHandle, SceneInstanceHandle, std::int32_t, std::uint32_t, std::string_view)> visualAsset;
    // World 更新中のみ公開済みの定義を借用する。要求の発行や GPU 転送は行わない
    std::function<const ModelAsset *(std::string_view)> modelDefinition;
    std::function<const MaterialProgram *(std::string_view)> materialProgram;
    // チケットだけを保持した旧貸出が、別世代の読み込みを参照・取消することを防ぐ
    std::function<bool(std::uint64_t, SceneInstanceHandle)> ownsRequest;
    // World Owner の更新中は準備済みの枠だけを操作する。実体の追加・復元は Scene 側が行う
    std::function<Result<std::uint64_t>(SceneInstanceHandle, std::string_view, ObjectPoolSettings)> preparePool;
    std::function<Result<ObjectPoolStats>(std::uint64_t)> poolStats;
    std::function<Result<EntityHandle>(std::uint64_t)> acquirePool;
    std::function<Result<bool>(SceneInstanceHandle)> returnToPool;
    // 再生状態を実体ごとに保持する GameRuntime にだけ操作を委譲する
    std::function<Result<CueScriptTimelineInfo>(SceneInstanceHandle, std::string_view, std::uint32_t, double, bool)>
        timeline;
};

/// @brief Host が Session 終了まで所有する。World Owner の更新と更新の間でのみ Host が読み戻す
struct ScriptDisplayState final
{
    DisplaySettings settings;
    std::uint64_t revision = 0;
    // Host がフレーム境界で確定した実効状態。表示設定の要求とは独立に更新する
    HardwareSnapshot hardware;
    // 要求中の解像度と区別し、現在のゲーム画像から余白を除いた縦横比を保持する
    float cameraAspect = game_view_aspect(settings);

    /// @brief Game View と初回の描画領域は描画側と同じ整数ピクセルの内接矩形から求める
    [[nodiscard]] static float game_view_aspect(const DisplaySettings &a_settings) noexcept
    {
        const auto rect = fit_display(a_settings.width, a_settings.height, a_settings.aspectWidth, a_settings.aspectHeight);
        return rect.height ? static_cast<float>(rect.width) / rect.height : 0.0f;
    }
};

/// @brief GameSession の Mixer 操作を World Owner 上で同期要求する。実際の再生の完了は待たない
/// 呼出中だけ Asset ID を借用する。非同期再生側へ渡す場合は、その側が ID を所有する
struct ScriptAudioServices final
{
    std::function<Result<void>(std::string_view, float)> playSound;
    std::function<Result<void>(ScriptAudioBus, float)> setVolume;
    std::function<Result<void>(std::string_view, float, std::stop_token)> playOwnedSound;
};

/// @brief ScriptSystem が所有し、World Owner の Callback でのみ同期利用するプロジェクト単位の保存先
class IScriptSaveStorage
{
  public:
    /// @brief 最後の停止通知後に保存先を解放する
    virtual ~IScriptSaveStorage() = default;
    /// @brief 保存済みの番号を昇順で返す
    [[nodiscard]] virtual Result<std::vector<std::uint32_t>> list() = 0;
    /// @brief 未保存は空の optional、読込失敗は Error とする
    [[nodiscard]] virtual Result<std::optional<std::vector<std::byte>>> load(std::uint32_t a_slot) = 0;
    /// @brief 入力は呼出中のみ借用し、置換成功時に永続化確認の有無を返す
    [[nodiscard]] virtual Result<bool> save(std::uint32_t a_slot, std::span<const std::byte> a_data) = 0;
    /// @brief 未保存なら false を返す
    [[nodiscard]] virtual Result<bool> remove(std::uint32_t a_slot) = 0;
    /// @brief Project の既定値を保ち Session の操作割当だけを差し替える
    [[nodiscard]] virtual Result<void> input_profile(InputProfileOperation, std::uint32_t,
                                                      const InputActionMap &, InputActionMap &)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.input_profile.unavailable"});
    }
};

/// @brief Session が所有する物理機能を同じ World の Callback 中だけ借りる
struct ScriptPhysicsServices final
{
    std::function<Result<std::optional<PhysicsRayHit>>(World &, const PhysicsRay &)> raycast;
    std::function<Result<void>(World &, EntityHandle, math::float3)> addForce;
    std::function<Result<void>(World &, EntityHandle, math::float3)> addImpulse;
    std::function<Result<std::optional<PhysicsRayHit>>(World &, const PhysicsShapeCast &)> castShape;
    std::function<Result<std::vector<EntityHandle>>(World &, const PhysicsBoxOverlap &)> overlapBox;
};

/// @brief World Owner Thread で Script Instance を生成・更新・停止してから Game DLL を解放する
/// World の終端失敗でも shutdown が全 Instance を回収する。再入と World の使い回しを拒否する
class ScriptSystem final : public WorldSystem
{
    struct State;
    struct CreateToken final
    {
    };

  public:
    /// @brief Factory が Module の所有権と空の実行状態を渡す
    ScriptSystem(CreateToken, std::unique_ptr<State> a_state) noexcept;
    /// @brief 正常な停止は World::shutdown が行う。残った ABI Token も Module より先に破棄する
    ~ScriptSystem() override;
    /// @brief Module を一意所有する System を作る。World::add_system へ渡して使う
    /// Asset Manager が指定された場合は System の停止と破棄まで借用する
    /// JobSystem を指定すると停止まで借用し、再構築時に不変な Script 設定の解決だけを並列化する
    [[nodiscard]] static Result<std::unique_ptr<ScriptSystem>> create(std::unique_ptr<RuntimeGameModule> a_module,
                                                                      scriptDiagnosticCallback a_report = {},
                                                                      ResourceManager *a_assets = nullptr,
                                                                      ScriptSceneServices a_scenes = {},
                                                                      InputActionMap a_inputActions = {},
                                                                      ScriptAudioServices a_audio = {},
                                                                      ScriptDisplayState *a_display = nullptr,
                                                                      std::unique_ptr<IScriptSaveStorage> a_saves = {},
                                                                      JobSystem *a_bindingJobs = nullptr);
    /// @brief 全割当を検証・生成し、対象の start を終えてから on_enable を呼ぶ
    /// 非 Active / 無効な Script も型の不一致を検出する
    [[nodiscard]] Result<void> initialize(World &a_world) override;
    /// @brief 再貸出の前に、旧世代の Script と購読、所有中の要求を停止する
    [[nodiscard]] Result<void> on_pool_returns(World &a_world) override;
    /// @brief 追加 Scene の Script 設定を現在の Module と照合する。失敗時は World を変更しない
    [[nodiscard]] Result<void> validate_scene(const Scene &a_scene) const;
    /// @brief World 更新間に保存項目と購読を候補で復元し、成功時だけ旧 DLL の所有を手放す
    [[nodiscard]] Result<void> reload(World &a_world, std::unique_ptr<RuntimeGameModule> a_module);
    /// @brief 追加・削除を照合し、有効な Script を登録順で更新する
    [[nodiscard]] Result<void> update(World &a_world, const WorldUpdateContext &a_context) override;
    /// @brief 物理更新と接触通知を終えた同じ World の PostUpdate から一度だけ呼ぶ
    [[nodiscard]] Result<void> dispatch_late_update(World &a_world);
    /// @brief Owner Thread で更新境界の再構築回数を返す。計測用で、初期化時の構築も含む
    [[nodiscard]] std::uint64_t schedule_builds() const noexcept;
    /// @brief Owner Thread で次の更新の再構築を要求する。比較計測でも同一の設定を使える
    void invalidate_schedule() noexcept;
    /// @brief 1 回の通過を同じ Entity の有効な Script だけへ登録順に届ける
    [[nodiscard]] Result<void> dispatch_animation_event(World &a_world, EntityHandle a_receiver,
                                                       std::uint32_t a_clip, std::uint32_t a_eventId);
    /// @brief Effect と同じ実体で実行中の Script へ再生の結果を通知する
    [[nodiscard]] Result<void> dispatch_effect_event(World &a_world, EntityHandle a_receiver, EffectEvent a_reason);
    /// @brief Owner Thread から World 更新後に、同じ Scene の有効な Script だけへ順に通知する
    /// 引数と文字列を呼出中だけ借用する。再入不可。失敗時は後続を呼ばず、それまでの処理は巻き戻さない
    [[nodiscard]] Result<void> dispatch_timeline_event(World &a_world, SceneInstanceHandle a_owner,
                                                       const CueScriptTimelineEvent &a_event);
    /// @brief 更新後の接触を有効な双方の Script に通知する。World Owner 上の同じ固定 Tick から呼ぶ
    /// 借用する Event は呼出中だけ参照し、失敗は World の回収に委ねる
    [[nodiscard]] Result<void> dispatch_collision_events(World &a_world, std::span<const CollisionEvent> a_events);
    /// @brief World Owner が更新の直前に所有値を設定する。更新後は空の値に戻す
    /// Scene の UI が消費した左ボタンは即時 UI へ渡さず、両 UI の入力をゲーム用の読み取りから除く
    void set_input_frame(const GameInputFrame &a_input, bool a_sceneUiConsumedLeft = false) noexcept;
    /// @brief World の初期化前に同じ World の物理窓口を設定する
    void set_physics_services(ScriptPhysicsServices a_physics) noexcept;
    /// @brief World Owner が直近 Tick の表示値を次の Tick まで借用する
    [[nodiscard]] std::span<const GameUiWidget> game_ui() const noexcept;
    /// @brief 次の更新または再読込まで有効。描画へ渡す前に所有値へ複写する
    [[nodiscard]] std::span<const GameUiShape> game_ui_shapes() const noexcept;
    /// @brief Owner Thread で次の Update に使う空き枠を指定する。超過分は描画と入力から除外する
    void set_game_ui_capacity(std::size_t a_count) noexcept;
    /// @brief Owner Thread の診断先へ実行継続可能な警告を通知する。診断先の例外を実行失敗にしない
    void warn(std::string_view a_message) const noexcept;
    /// @brief 直前の Update で枠を超えた要素の件数を返す
    [[nodiscard]] std::size_t skipped_game_ui() const noexcept;
    /// @brief 有効な Script を無効化してから逆順で一度だけ停止し、失敗しても全 Token の回収を試みる
    /// Entity の削除後も呼ばれるため、on_disable や stop の GameObject は既に無効な場合がある
    [[nodiscard]] Result<void> shutdown(World &a_world) override;
    /// @brief Owner の Update 前境界で設定を適用する。成功値は DLL setter も受理したことを表す
    /// Play Inspector は Setter に入る前の拒否だけを再試行できる。出力先は呼出中だけ借用する
    [[nodiscard]] Result<void> set_property(World &a_world, EntityHandle a_entity, std::string_view a_instanceId,
                                            const ScriptPropertyValue &a_value, bool *a_startedSetter = nullptr);

  private:
    /// @brief 共有する実行文脈で有効な購読先だけに通知する
    [[nodiscard]] Result<void> dispatch_playback_event(World &a_world, EntityHandle a_receiver,
                                                      std::uint32_t a_clip, std::uint32_t a_eventId, bool a_isEffect);
    std::unique_ptr<State> m_state;
};

/// @brief 実体化済み Scene の Script 設定を World に追加する。Preview では呼ばず実行 World だけで使う
/// 失敗時は呼出側が Instance / World を回収し、部分状態を実行しない
[[nodiscard]] Result<void> attach_scene_scripts(const Scene &a_scene, World &a_world, SceneInstanceHandle a_instance);
} // namespace cue
