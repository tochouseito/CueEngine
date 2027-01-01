#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <Editor/PrefabOverrides.h>
#include <Editor/SceneDocument.h>
#include <Platform/FileSystem.h>
#include <RenderData/RenderScene.h>
#include <Runtime/WorldHandle.h>
#include <Scene/Prefab.h>

namespace cue
{
class World;
class TransformComponent;
struct EffectEmitterDesc;

/// @brief 追加選択では最後に加えた Object を Inspector と Gizmo の操作対象とする
enum class EditorSelectionMode
{
    Replace,
    Toggle,
    Subtree,
    AddSubtree,
};

/// @brief Editor が追加・削除できる Scene Component
enum class EditorComponentKind
{
    Mesh,
    Camera,
    Collider,
    RigidBody,
    PointLight,
    AudioSource,
    DirectionalLight,
    SpotLight,
    Effect,
    LineRenderer,
    GameUi,
    Navigation,
    Spline,
};

// Material の空 ID は既定の描画設定を表す
using editorComponentValues =
    std::variant<math::floatTransform, SceneMeshDescriptor, SceneCameraDescriptor, SceneMaterialDescriptor,
                 SceneColliderDescriptor, SceneRigidBodyDescriptor, ScenePointLightDescriptor,
                 SceneAudioSourceDescriptor, SceneDirectionalLightDescriptor, SceneSpotLightDescriptor,
                 SceneEffectDescriptor, RenderLine, GameUiElement, NavigationSettings, SceneSplineDescriptor>;

/// @brief 追加とリセットで同じ直線を使う。端点に接線を持たせ、すぐに曲げられるようにする
[[nodiscard]] inline SceneSplineDescriptor default_editor_spline()
{
    constexpr math::float3 axis{2.0f, 0.0f, 0.0f};
    return {
        {{{}, axis, axis, math::SplineInterpolation::Hermite}, {axis, axis, axis, math::SplineInterpolation::Hermite}},
        false};
}

/// @brief 一つの演出だけを操作する。空 ID は新規、削除は対象 ID だけを使う
/// UI が借りていた Scene の世代を照合し、別の編集が確定した後に古い内容で上書きしない
struct EditorTimelineEdit final
{
    std::string sceneId;
    std::uint64_t revision{};
    SceneTimeline definition;
    bool remove{};
};

/// @brief 配置時だけ借用する Mesh 名と登録済み Asset ID
struct EditorMeshGroupPart final
{
    std::string_view name;
    std::string_view meshId;
};

/// @brief 一度の配置で生成する Node。親は同じ配列の先行要素を指す
struct EditorMeshGroupNode final
{
    std::string_view name;
    std::optional<std::size_t> parentIndex;
    math::floatTransform localTransform;
    std::vector<SceneMeshDescriptor> meshes;
};

/// @brief Preview Snapshot へ渡す Camera の選択元
enum class EditorPreviewCamera
{
    FirstActive,
    GameView,
};

/// @brief Host が与える配置と ID 発行サービス。Native API は公開しない
struct EditorApplicationConfig final
{
    std::optional<Path> sceneFile;
    std::optional<Path> contentRoot;
    std::function<Result<std::string>()> generateId;
    // 未指定は World::create。Test は候補 World の生成失敗をここへ注入できる
    std::function<Result<std::unique_ptr<World>>()> createWorld;
};

/// @brief Prefab 編集の戻り先。破棄した編集を復活させないよう、表示状態だけを保持する
struct EditorDocumentLocation final
{
    Path file;
    std::string selection;
    std::string gameCameraId;
    std::optional<math::floatTransform> sceneCamera;
};

/// @brief 編集操作を検証し、SceneDocument と派生 Preview World を Main の確定境界で更新する
/// 全操作・破棄は生成 Thread で直列化する。借用先は次の構造変更・読込・停止で失効する
/// UI はこの操作 API を呼び、World / FileSystem を直接変更しない
class EditorApplication final
{
    class CreateToken final
    {
        friend class EditorApplication;
        /// @brief Factory 以外から空の Application を生成させない
        CreateToken() = default;

      public:
        /// @brief make_unique の Constructor 引数へ Key を移す
        CreateToken(CreateToken &&) = default;
    };

  public:
    /// @brief Factory だけが空の所有状態を生成する
    explicit EditorApplication(CreateToken) noexcept;
    /// @brief Scene と Preview を用意する。未指定 Scene は Camera を持つ新規 Scene とする
    /// 候補の生成・実体化失敗では部分 Document を公開しない
    [[nodiscard]] static Result<std::unique_ptr<EditorApplication>> create(std::optional<Scene> a_initialScene,
                                                                           EditorApplicationConfig a_config = {});
    /// @brief Owner Thread で Preview を停止してから Document を解放する
    ~EditorApplication();
    /// @brief World 所有を複製しない
    EditorApplication(const EditorApplication &) = delete;
    /// @brief World 所有を複製しない
    EditorApplication &operator=(const EditorApplication &) = delete;
    /// @brief Owner Thread から不変の編集正本を借用する。停止前だけ利用する
    [[nodiscard]] const SceneDocument &document() const noexcept;
    /// @brief Owner Thread の停止前だけ Preview の存在を返す。World の借用は公開しない
    [[nodiscard]] bool has_preview() const noexcept;
    /// @brief Preview を同期し、描画側へ独立した所有値を返す。Owner Thread で直列に呼ぶ
    [[nodiscard]] Result<SceneRenderSnapshot> preview_snapshot(
        bool a_includeObjectIds = false, EditorPreviewCamera a_camera = EditorPreviewCamera::FirstActive,
        const std::function<Result<std::span<const EffectEmitterDesc>>(std::string_view)> &a_resolveEffect = {});
    /// @brief 停止中の Game View に使う有効な Camera を選ぶ。空 ID で選択を解除する
    /// Owner Thread 専用。無効な選択では以前の値を維持し、Scene の変更履歴は使わない
    [[nodiscard]] Result<void> select_game_view_camera(std::string_view a_objectId);
    /// @brief UI が構築中だけ借用する Camera の永続 ID。空は未選択を表す
    [[nodiscard]] std::string_view game_view_camera_id() const noexcept;
    /// @brief 永続 Object ID の現在の Preview 姿勢を複写する。停止・別 Thread・未存在は拒否する
    [[nodiscard]] Result<math::floatTransform> read_preview_transform(std::string_view a_objectId) const;
    /// @brief 現在の Preview からワールド位置・回転を値で返す。Owner Thread 専用
    [[nodiscard]] Result<math::floatTransform> read_preview_world_pose(std::string_view a_objectId) const;
    /// @brief 現在の Preview Instance を Owner Thread へ返す
    [[nodiscard]] std::optional<SceneInstanceHandle> preview_instance() const noexcept;
    /// @brief Camera を持つ未保存 Scene へ切り替える。未保存確認は Host の責務
    [[nodiscard]] Result<void> new_scene(std::string_view a_name = "Untitled");
    /// @brief Content 内の Scene または Prefab と候補 World を準備してから切り替える
    /// 未保存確認は Host が行う
    [[nodiscard]] Result<void> open_scene(IFileSystem &a_files, const Path &a_file,
                                          std::optional<math::floatTransform> a_previousCamera = {});
    /// @brief 元の Scene から直前の親までの戻り先。借用は文書の切り替えまで
    [[nodiscard]] std::span<const EditorDocumentLocation> prefab_trail() const noexcept;
    /// @brief 復旧 Scene を未保存の Document として公開する。失敗時は現在の Preview を保つ
    [[nodiscard]] Result<void> restore_scene(Scene a_scene, std::optional<Path> a_original, std::string a_savedText = {});
    /// @brief 起動時に保存先だけを指定した新規 Scene の競合検出用に、編集前の保存先を記録する
    [[nodiscard]] Result<void> capture_initial_scene_file(IFileSystem &a_files);
    /// @brief 原子的な公開経路で保存する。公開前の失敗は保存先・保存基準を維持する
    /// 公開成功で保存基準を更新する。電源断への Durability 未確認は成功値で別途伝える
    /// 初回保存で既存 File へ保存する場合は、Host の上書き確認が必要
    [[nodiscard]] Result<FileSaveOutcome> save_scene(IFileSystem &a_files, const Path &a_file,
                                                    bool a_overwriteConfirmed = false);
    /// @brief 選択した Object と子孫から新しい Prefab を保存する。元の Document は保持する
    [[nodiscard]] Result<FileSaveOutcome> create_prefab(IFileSystem &a_files, const Path &a_file,
                                                        std::string_view a_objectId);
    /// @brief 保存済みの原本を基底に新規 Variant を作成する。Owner Thread 専用で編集中の文書と既存ファイルを変更しない
    [[nodiscard]] Result<FileSaveOutcome> create_prefab_variant(IFileSystem &a_files, const Path &a_source,
                                                                const Path &a_file);
    /// @brief Prefab を新しい ID へ変換して現在の Scene に配置し、一回の Undo 操作として記録する
    [[nodiscard]] Result<void> place_prefab(IFileSystem &a_files, const Path &a_file);
    /// @brief 選択した配置と同じ原本の変更を現在の Scene に一括反映する。Owner Thread 専用
    /// 競合時は履歴と編集中の値を保つ。保存と未読込 Scene の更新は行わない
    [[nodiscard]] Result<void> update_prefab(IFileSystem &a_files, const Path &a_file, std::string_view a_objectId);
    /// @brief 全原本を末端から照合し、全配置の差分反映を一回の Undo にまとめる
    [[nodiscard]] Result<void> update_all_prefabs(IFileSystem &a_files);
    /// @brief 確認時の配置と Revision が一致するときだけ実行する。Owner Thread 専用、再入不可
    /// Apply は原本も置換する。失敗時は原本・Document・履歴を維持し、Scene の保存は別操作とする
    [[nodiscard]] Result<void> edit_prefab(IFileSystem &a_files, const Path &a_file, std::string_view a_objectId,
                                           const PrefabEdit &a_edit);
    /// @brief UUID を発行して Cube を追加・選択し、作成した ID を返す
    [[nodiscard]] Result<std::string> add_cube();
    /// @brief UI 専用 Object と任意の親を一つの Undo 単位として追加する
    [[nodiscard]] Result<std::string> add_game_ui(std::string_view a_name, const GameUiElement &a_element,
                                                 std::string_view a_parent = {});
    /// @brief 登録済み Mesh と既定 Material を持つ Object を一回の Undo 操作で追加する
    [[nodiscard]] Result<std::string> add_mesh_object(std::string_view a_name, std::string_view a_meshId,
                                                     std::string_view a_materialId = {});
    /// @brief Mesh 群と親を一度の編集で配置して選択する。いずれかの Mesh が配置済みなら false
    /// メインスレッド専用。失敗では Document と履歴を維持する
    [[nodiscard]] Result<bool> place_mesh_group(std::string_view a_name, std::span<const EditorMeshGroupPart> a_parts);
    /// @brief 親子関係を持つ Mesh Node を配置し、一度に Undo できるようにする
    /// メインスレッド専用。配置済みの Asset が含まれる場合は現在の Document を保持する
    [[nodiscard]] Result<bool> place_mesh_nodes(std::string_view a_name, std::span<const EditorMeshGroupNode> a_nodes);
    /// @brief 永続 ID と子孫を一回の Undo で削除する。複数削除は対象 ID が主選択のときだけ許可する
    [[nodiscard]] Result<void> delete_object(std::string_view a_objectId, bool a_includeSelection = false);
    /// @brief 永続 ID を維持して表示名を変更する。候補の失敗では正本と履歴を維持する
    [[nodiscard]] Result<void> rename_object(std::string_view a_objectId, std::string_view a_name);
    /// @brief ワールド行列を保つ Local を求めた上で親を変更する。空の親 ID はルート
    [[nodiscard]] Result<void> reparent_object(std::string_view a_objectId, std::string_view a_parentId);
    /// @brief Owner Thread で永続 ID の選択だけを更新する。Replace の空 ID は選択解除、失敗時は選択を維持する
    [[nodiscard]] Result<void> select_object(std::string_view a_objectId,
                                            EditorSelectionMode a_mode = EditorSelectionMode::Replace);
    /// @brief 既存 Object へ既定の Component を一回の Undo 操作で追加する。Mesh の既定は Cube
    /// Owner Thread 専用。重複、Transform Draft 中、候補の検証失敗では正本と履歴を維持する
    [[nodiscard]] Result<void> add_component(std::string_view a_objectId, EditorComponentKind a_kind);
    /// @brief Component を一回の Undo 操作で外す。Mesh の Material と Collider の RigidBody は同時に外す
    /// Owner Thread 専用。候補の検証・Preview 生成失敗時は正本と履歴を維持する
    [[nodiscard]] Result<void> remove_component(std::string_view a_objectId, EditorComponentKind a_kind);
    /// @brief Controller の割り当て・解除と共有定義の更新をひとつの履歴に記録する
    /// Owner Thread 専用。ID 未発行の定義には新しい ID を割り当て、失敗時は編集中の Scene を維持する
    [[nodiscard]] Result<void> set_animation_controller(std::string_view a_objectId,
                                                       std::shared_ptr<const AnimationController> a_controller);
    /// @brief 一つの Component の設定を既存 Object に適用し、一回の Undo 操作として確定する
    [[nodiscard]] Result<void> set_component_values(std::string_view a_objectId, const editorComponentValues &a_values);
    /// @brief Scene の環境光を履歴に記録する。失敗では正本を維持し、Prefab では変更を受け付けない
    [[nodiscard]] Result<void> set_ambient_light(std::optional<SceneAmbientLightDescriptor> a_ambientLight);
    /// @brief 起動 Scene で使う Mixer を一括検証し、成功時だけ履歴に積む
    [[nodiscard]] Result<void> set_audio_mixer(const AudioMixerSettings &a_mixer);
    /// @brief 新しい Timeline・Track・Event の空 ID を発行し、検証後に一操作として確定する
    /// Owner Thread 専用。Prefab と編集中の Transform は拒否し、失敗時は履歴も変更しない
    [[nodiscard]] Result<void> edit_timeline(EditorTimelineEdit a_edit);
    /// @brief Scene の Bake 結果を所有し一回の Undo で復元する。Owner Thread 専用
    [[nodiscard]] Result<void> set_navigation_bake(std::string_view a_bake);
    /// @brief 背景の Cubemap 設定を一回の Undo として確定する。Owner Thread 専用で Prefab は対象外
    /// nullopt で割り当てを解除し、検証とプレビュー準備に失敗した場合は正本・履歴を維持する
    [[nodiscard]] Result<void> set_skybox(std::optional<SceneSkyboxDescriptor> a_skybox);
    /// @brief 一回の Transform 操作として確定する。失敗時は Data と履歴を維持する
    [[nodiscard]] Result<void> set_transform(std::string_view a_objectId, const math::floatTransform &a_transform);
    /// @brief Mesh の Material または非 Mesh の Decal を一回の Undo 操作として確定する。空の ID で解除する
    /// Scene の検証と Preview 準備の失敗時は正本・履歴を維持する
    [[nodiscard]] Result<void> set_material(std::string_view a_objectId, std::string_view a_assetId,
                                            bool a_isDecal = false);
    /// @brief Object の Slot 差し替えを一回の Undo 操作で確定する。空の Material ID でモデルの既定値へ戻す
    /// 検証と Preview の準備に失敗した場合は正本と履歴を維持する
    [[nodiscard]] Result<void> set_material_slot(std::string_view a_objectId, std::string_view a_slotId,
                                                  std::string_view a_assetId);
    /// @brief Script の割当・設定を一回の Undo 操作で置き換える。未解決型も保存し、Preview では実行しない
    /// 候補の検証・Preview 生成失敗では正本・履歴を維持する。Transform Draft 中は拒否する
    [[nodiscard]] Result<void> set_scripts(std::string_view a_objectId, std::vector<ScriptDescriptor> a_scripts);
    /// @brief 指定 Script の編集可能な値を一度に確定する。未指定は既定値へ戻す
    /// 同じ Owner Thread 上で実行し、失敗時は割当・履歴を維持する
    [[nodiscard]] Result<void> set_script_values(std::string_view a_objectId, std::string_view a_instanceId,
                                                const ScriptTypeDescriptor &a_type,
                                                std::optional<std::span<const ScriptPropertyValue>> a_values);
    /// @brief Project から削除済みの Script 型を Undo / Redo の値から除く。Owner Thread でのみ呼ぶ
    void forget_script_history(std::string_view a_typeId) noexcept;
    /// @brief Transform 編集の開始値を保持する。二重開始は拒否する
    [[nodiscard]] Result<void> begin_transform_edit(std::string_view a_objectId);
    /// @brief Draft と既存 Entity を更新する。毎回の World 再生成は行わない
    [[nodiscard]] Result<void> preview_transform(const math::floatTransform &a_transform);
    /// @brief 最終値だけを一回の Undo 操作として記録する
    [[nodiscard]] Result<void> commit_transform_edit();
    /// @brief 開始前の Transform へ復元し、履歴を増やさず編集を終える
    [[nodiscard]] Result<void> cancel_transform_edit();
    /// @brief 一回の確定操作を戻す。原本の書換え時だけ FileSystem を呼出中に借り、失敗時は履歴位置を保つ
    [[nodiscard]] Result<void> undo(IFileSystem *a_files = nullptr);
    /// @brief 戻した操作を同じ永続 ID で再適用する。原本の書換え時だけ FileSystem を呼出中に借りる
    [[nodiscard]] Result<void> redo(IFileSystem *a_files = nullptr);
    /// @brief Preview を停止する。停止後の変更操作を拒否し、繰返し呼べる
    [[nodiscard]] Result<void> shutdown();

  private:
    struct PreparedPreview;
    /// @brief 生成 ID・同名回避・選択と履歴の確定は UI と Mesh で共有する
    [[nodiscard]] Result<std::string> add_named_object(std::string_view a_name, std::string_view a_meshId,
                                                       std::string_view a_materialId, const GameUiElement *a_ui,
                                                       std::string_view a_parent);
    /// @brief Owner / 停止 / 再入と Revision の前提を検証する
    [[nodiscard]] Result<void> check_access() const;
    /// @brief Snapshot 抽出前に Preview の Transform Cache を同期する
    [[nodiscard]] Result<void> synchronize_preview();
    /// @brief 指定 Scene の候補 World を部分公開せずに作る
    [[nodiscard]] Result<PreparedPreview> prepare_preview(const Scene &a_scene);
    /// @brief 完成済み候補を公開し、旧 World を停止・回収する
    void replace_preview(PreparedPreview a_preview) noexcept;
    /// @brief 構造変更後の Scene と Preview を準備し、両方が成功した後に公開する
    [[nodiscard]] Result<void> apply_scene_structure(SceneDescriptor a_descriptor, IFileSystem *a_files = nullptr,
        const SceneDocument::PrefabWrite *a_write = nullptr, bool a_isUndo = false);
    /// @brief 一括配置した構造、選択、履歴を候補 Scene の検証成功時だけ確定する
    [[nodiscard]] Result<void> apply_added_objects(SceneDescriptor a_descriptor, SceneDocument::Command a_command,
                                                   IFileSystem *a_files = nullptr);
    /// @brief Preview の同じ Object にある Transform を呼出中だけ借用する
    [[nodiscard]] Result<const TransformComponent *> find_preview_transform(std::string_view a_objectId) const;
    /// @brief Transform を持たない Object では最も近い祖先の行列を返す
    [[nodiscard]] Result<math::float4x4> preview_world_matrix(std::size_t a_index) const;
    /// @brief 検証と Preview 生成に成功した Object だけを履歴へ積む
    [[nodiscard]] Result<void> apply_object_edit(SceneDescriptor a_descriptor, std::size_t a_index);
    /// @brief 検証済み Scene の一つの Transform を既存 Preview へ適用する
    [[nodiscard]] Result<void> apply_preview_transform(std::string_view a_id, const math::floatTransform &a_value);
    /// @brief 生成サービスから Scene / Object に使える UUID を取得する
    [[nodiscard]] Result<std::string> generate_id();
    /// @brief 配置先からの循環も検査して、直接参照する原本の展開済み定義を返す
    [[nodiscard]] Result<Prefab> load_prefab_source(IFileSystem &a_files, const Path &a_path,
                                                    bool a_isPlacement = true) const;
    /// @brief 新規配置の ID と内部参照を生成する。履歴を作らないときは新規 Variant の基底として記録する
    [[nodiscard]] Result<void> append_prefab(SceneDescriptor &a_target, const Prefab &a_prefab,
                                             SceneDocument::Command *a_command);
    /// @brief 新規原本を依存検査後に公開し、失敗時は保存先を変更しない
    [[nodiscard]] Result<FileSaveOutcome> publish_prefab(IFileSystem &a_files, const Path &a_path,
                                                         SceneDescriptor a_descriptor) const;
    /// @brief 保存する入れ子の原本を照合する。同期が必要な場合は変更せずに返す
    [[nodiscard]] Result<Prefab> prepare_prefab_save(IFileSystem &a_files, const Path &a_path,
                                                     SceneDescriptor a_descriptor) const;
    /// @brief 更新前後の配置だけを履歴に残す。空 ID は全配置を対象とする
    [[nodiscard]] Result<void> commit_prefab_updates(SceneDescriptor a_descriptor, std::string_view a_sourceId);
    /// @brief 新規 Scene を検証済みの所有値として用意する
    [[nodiscard]] Result<Scene> make_new_scene(std::string_view a_name);
    /// @brief Path を絶対化し、Content 境界・Link・拡張子を検証する
    [[nodiscard]] Result<Path> validate_file(IFileSystem &a_files, const Path &a_file, bool a_isSaving,
                                             bool a_isPrefab = false);
    /// @brief Transform の候補を準備し、Preview と Data を確定する
    [[nodiscard]] Result<void> change_transform(std::string_view a_id, const math::floatTransform &a_value);
    /// @brief Undo / Redo の方向で操作候補を構築して確定する
    [[nodiscard]] Result<void> apply_history(bool a_isRedo, IFileSystem *a_files);

    std::thread::id m_owner;
    EditorApplicationConfig m_config;
    std::unique_ptr<SceneDocument> m_document;
    std::unique_ptr<World> m_world;
    std::optional<SceneInstanceHandle> m_instance;
    std::string m_gameViewCameraId;
    std::vector<EditorDocumentLocation> m_prefabTrail;
    bool m_isStopped = false;
    bool m_isMutating = false;
};
} // namespace cue
