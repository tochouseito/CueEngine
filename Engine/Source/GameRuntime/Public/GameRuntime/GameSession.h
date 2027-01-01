#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <Assets/EffectAsset.h>
#include <Audio/AudioSystem.h>
#include <Foundation/GameInput.h>
#include <Foundation/Result.h>
#include <GameRuntime/SaveSlots.h>
#include <Math/Transform.h>
#include <RenderData/RenderScene.h>
#include <Runtime/GameUiFocus.h>
#include <Runtime/PhysicsSettings.h>
#include <Runtime/WorldHandle.h>
#include <Scene/Scene.h>
#include <ScriptRuntime/ScriptSystem.h>

namespace cue
{
class GameAnimation;
class GameTimelines;
class TimelinePlayback;
class JobSystem;
class ResourceManager;
class SceneStreaming;
class World;
class TransformComponent;
struct EffectResource;
struct TextureResource;
struct MaterialResource;
struct ModelResource;
struct SceneResource;

/// @brief Host が保存領域を選び、FileSystem は Session の破棄まで借用する
struct GameSaveConfig final
{
    IFileSystem *files = nullptr;
    std::string projectId;
    SaveDomain domain = SaveDomain::Product;
};

/// @brief World Owner が描画資源を準備し、実体化が成功した更新境界でだけ採用する
/// 全 Callback が揃っている場合に使用する。捕捉先を Session の停止まで生存させる
struct SceneAssetPreparation final
{
    // 借用した CPU 資源から次の世代を準備する。失敗時は現在の世代を維持する
    std::function<Result<void>(std::span<const std::shared_ptr<const ModelResource>>,
                               std::span<const std::shared_ptr<const MaterialResource>>)> begin;
    // 描画資源が揃うまで待機せず false を返す
    std::function<Result<bool>()> poll;
    // 準備完了後に旧世代を置き換える
    std::function<Result<void>()> commit;
    // 候補を破棄する。GPU 側で必要な資源の保持は Host が担当する
    std::function<void()> cancel;
};

/// @brief Scene の読込元と、生存中の全 Instance に必要な描画資源の公開先
/// 描画資源の公開は World Owner 上で行い、参照引数は呼出中だけ借用する
struct SceneLoadingConfig final
{
    // 製品は Pack 索引を含めて検証する。Job が有効なら Worker から呼ぶ
    // Callback の捕捉先は Session と JobSystem の停止完了まで保持する
    std::function<Result<Scene>(const SceneResource &)> parseScene;
    // 検証済みの全資源を置き換える。失敗時は以前の描画資源を維持する
    // 第三引数が true の場合は Unload。進行中の転送を待たず、次の更新へ延期できる
    std::function<Result<void>(std::span<const std::shared_ptr<const ModelResource>>,
                               std::span<const std::shared_ptr<const MaterialResource>>, bool)> publishAssets;
    std::vector<std::shared_ptr<const ModelResource>> startupModels;
    std::vector<std::shared_ptr<const MaterialResource>> startupMaterials;
    // Owner は更新中だけ借用する。Worker がない場合は本文解析だけを Owner で行う
    JobSystem *jobs = nullptr;
    // 動的 Scene / Prefab の追加に使用する。未指定なら publishAssets で同期公開する
    SceneAssetPreparation prepareAssets;
    // Play では追加 Scene の定義を Inspector 用に保持する
    bool hasPlayInspector = false;
    std::vector<std::shared_ptr<const EffectResource>> startupEffects;
    PhysicsSettings physics;
    // jobs を Session の停止まで借用し、Script 割当の設定解決だけを並列化する。既定は逐次実行
    bool parallelScriptBindings = false;
};

/// @brief 追加 Scene の公開中だけ有効な要求番号と不変な編集用定義。World の寿命は延長しない
struct LoadedSceneView final
{
    std::uint64_t ticket;
    std::shared_ptr<const Scene> definition;
};

/// @brief 起動 Scene 破棄後の空の設定と対応する Cubemap を同じ世代で保持する
struct SceneSkyboxView final
{
    std::optional<SceneSkyboxDescriptor> settings;
    std::shared_ptr<const TextureResource> texture;
};

/// @brief Play / 製品に共通する実行 World と Script を一意所有する。Window / Renderer / IPC は持たない
/// 生成・更新・抽出・停止・破棄は生成 Thread で直列化する。実行失敗後は停止以外の実行を拒否する
class GameSession final
{
    struct CreateToken final
    {
    };

  public:
    /// @brief Factory が検証した実行 World を所有する
    GameSession(CreateToken, std::unique_ptr<World> a_world, SceneInstanceHandle a_instance,
                ScriptSystem *a_scripts, std::unique_ptr<SceneStreaming> a_scenes,
                std::optional<RenderAmbientLight> a_ambientLight, std::unique_ptr<IAudioSystem> a_audio) noexcept;
    /// @brief Owner Thread で未停止の Script と World を回収する
    ~GameSession();
    GameSession(const GameSession &) = delete;
    GameSession &operator=(const GameSession &) = delete;
    /// @brief Scene を実体化し、Module を所有する ScriptSystem の初期化まで完成させる
    /// 途中失敗では部分 Session を公開しない。Module と World は呼出 Thread で回収する
    /// Asset Manager を指定する場合は Session の shutdown と破棄まで生存させる
    [[nodiscard]] static Result<std::unique_ptr<GameSession>> create(const Scene &a_scene,
                                                                     std::unique_ptr<RuntimeGameModule> a_module,
                                                                     scriptDiagnosticCallback a_report = {},
                                                                     ResourceManager *a_assets = nullptr,
                                                                     SceneLoadingConfig a_scenes = {},
                                                                     InputActionMap a_inputActions = {},
                                                                     std::unique_ptr<IAudioSystem> a_audio = {},
                                                                     ScriptDisplayState *a_display = nullptr,
                                                                     GameSaveConfig a_saves = {});
    /// @brief 外部の時間入力で Script と Transform を更新する。FPS 制御は Host が担当する
    [[nodiscard]] Result<void> update(std::chrono::nanoseconds a_deltaTime, const GameInputFrame &a_input = {});
    /// @brief 描画側へ渡せる独立した値を抽出する。World / Component の借用を含めない
    [[nodiscard]] Result<SceneRenderSnapshot> snapshot(bool a_includeObjectIds = false);
    /// @brief 実行 Scene 内の Object / Script を指定し、次の更新前境界で設定を反映する
    /// 未存在 Object は拒否し、Setter の失敗では以後の実行を止める
    [[nodiscard]] Result<void> set_property(std::string_view a_objectId, std::string_view a_instanceId,
                                            const ScriptPropertyValue &a_value);
    /// @brief Script を停止して World を回収する。失敗があっても完了し、繰返し呼べる
    [[nodiscard]] Result<void> shutdown();
    /// @brief 正常に完了した Simulation 更新回数を返す。FPS や描画 Frame 数とは異なる
    [[nodiscard]] std::uint64_t completed_ticks() const noexcept;
    /// @brief Owner Thread で実行中の Object の Local Transform を値として取得する
    [[nodiscard]] Result<math::floatTransform> read_transform(std::string_view a_objectId) const;
    /// @brief Owner Thread の更新境界で Local Transform を変更する。無効な入力で実行状態を変更しない
    [[nodiscard]] Result<void> set_transform(std::string_view a_objectId, const math::floatTransform &a_value);
    /// @brief 更新と更新の間で Script だけを交換する。候補を拒否しても現在の Session は継続する
    [[nodiscard]] Result<void> reload_scripts(std::unique_ptr<RuntimeGameModule> a_module);
    /// @brief Owner Thread で Session が次の操作を受け付けられるか返す
    [[nodiscard]] bool is_running() const noexcept;

    /// @brief Owner Thread で起動 Scene の空を描画してよいか確認する
    [[nodiscard]] bool has_startup_scene() const noexcept;
    /// @brief Owner でのみ使用する。Play の追加 Scene を要求順に取得し、アンロード後の要求番号は再利用しない
    [[nodiscard]] std::vector<LoadedSceneView> loaded_scenes() const;
    /// @brief Owner で次の Tick まで借用する。起動中または追加 Scene がなければ空
    [[nodiscard]] const SceneSkyboxView *active_streamed_skybox() const noexcept;
    /// @brief Owner Thread で公開済みの追加 Scene が保持する Sprite の所有参照を取得する
    [[nodiscard]] std::shared_ptr<const TextureResource> sprite(std::string_view a_id) const noexcept;
    /// @brief Session 所有 Thread で出力先の有無を確認する。無音での継続中は false を返す
    [[nodiscard]] bool has_audio_output() const noexcept { return m_audio && m_audio->has_output(); }

  private:
    /// @brief Thread・再入・停止・終端失敗を検証する
    [[nodiscard]] Result<void> check_running() const;
    /// @brief Scene 公開・返却から World 更新までを処理し、外部への計測値送信は呼び出し元に戻してから行う
    [[nodiscard]] Result<void> advance_tick(std::chrono::nanoseconds a_deltaTime, const GameInputFrame &a_input);
    /// @brief 起動 Scene の UUID または追加 Scene の複合キーを解決する。破棄済みの番号は拒否する
    [[nodiscard]] Result<EntityHandle> resolve_play_entity(std::string_view a_objectId) const;
    /// @brief 実行状態と対象 Scene の ID を検証し、読み書きの間だけ Transform を借用する
    [[nodiscard]] Result<TransformComponent *> find_transform(std::string_view a_objectId) const;
    /// @brief 前回の時刻を含めずに今回到達した発音点を処理する。先頭再生は負の開始時刻を渡す
    [[nodiscard]] Result<void> trigger_effect_audio(EntityHandle a_entity, std::string_view a_assetId, double a_before,
                                                    double a_after);
    /// @brief 音声と同じ Tick の終端を判定し、列挙を終えてから Script に通知する
    [[nodiscard]] Result<void> advance_effects(double a_seconds);
    std::thread::id m_owner;
    // Script の停止 Callback が終わった後に Audio Worker を停止する
    std::unique_ptr<IAudioSystem> m_audio;
    // Stop Callback が呼ばれる World を先に破棄してから、Scene 要求の所有値を返す
    std::unique_ptr<SceneStreaming> m_scenes;
    std::unique_ptr<GameTimelines> m_timelines;
    std::unique_ptr<World> m_world;
    std::unique_ptr<TimelinePlayback> m_timelinePlayback;
    SceneInstanceHandle m_instance;
    ScriptSystem *m_scripts = nullptr;
    // 追加 Scene の Load / Unload で画面全体の照明が変わらないよう起動 Scene の値を保持する
    std::optional<RenderAmbientLight> m_ambientLight;
    std::optional<Error> m_failure;
    std::optional<EntityHandle> m_gameUiCapture;
    GameUiFocus m_gameUiFocus;
    /// @brief World 同期後に Scene 音源を差し替え、破棄と無効化を音声スレッドへ通知する
    void sync_audio();
    AudioScene m_audioScene;
    bool m_warnedAudio = false;
    GameAnimation *m_animation = nullptr;
    bool m_warnedUiCapacity = false;
    bool m_warnedEffectCapacity = false;
    bool m_warnedEffectAudio = false;
    std::uint64_t m_completedTicks = 0;
    double m_animationTimeSeconds = 0.0;
    bool m_isBusy = false;
    bool m_isStopped = false;
};
} // namespace cue
