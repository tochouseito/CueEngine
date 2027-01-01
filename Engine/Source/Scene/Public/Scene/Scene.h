#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <Assets/AssetId.h>
#include <Assets/BuiltinMesh.h>
#include <Assets/CameraRail.h>
#include <Assets/DiffuseIbl.h>
#include <Assets/SceneAssetFormat.h>
#include <Assets/SplineMotion.h>
#include <Audio/AudioScene.h>
#include <Foundation/Path.h>
#include <Math/Spline.h>
#include <Math/Transform.h>
#include <Navigation/NavigationSettings.h>
#include <RenderData/AnimationController.h>
#include <RenderData/AnimationPlayback.h>
#include <RenderData/GameUi.h>
#include <RenderData/RenderLine.h>
#include <Scene/Timeline.h>
#include <ScriptData/ScriptData.h>

namespace cue
{
class AssetPack;
class IFileSystem;
class PrefabRevision;

/// @brief Local 制御点と再生設定を保存し、距離表は各実体の Transform から構築する
struct SceneSplineDescriptor final
{
    std::vector<math::SplineControlPoint> points;
    bool isClosed = false;
    SplineMotion motion{};

    /// @brief 制御点の順序と閉路設定を含めて比較する
    [[nodiscard]] bool operator==(const SceneSplineDescriptor &) const = default;
};

/// @brief 同じ Scene / Prefab 実体の Object ID で経路と任意の注視先を指定する
struct SceneCameraRail final
{
    std::string splineId;
    std::string lookAtId;
    CameraRailSettings settings{};

    /// @brief 参照先と再生設定の一致を調べる
    [[nodiscard]] bool operator==(const SceneCameraRail &) const = default;
};

/// @brief 保存用の透視 Camera 設定。Runtime Component や表示先の Aspect を保存しない
struct SceneCameraDescriptor final
{
    float verticalFovRadians = math::degrees_to_radians(60.0f);
    float nearClip = 0.1f;
    float farClip = 1000.0f;
    std::optional<SceneCameraRail> rail;

    /// @brief Inspector の編集を投影と経路の両方で判定する
    [[nodiscard]] bool operator==(const SceneCameraDescriptor &) const = default;
};

/// @brief 保存用 Mesh の永続参照。MeshHandle や File Path を Identity としない
struct SceneMeshDescriptor final
{
    std::string assetId{k_cubeMeshId};
    std::optional<std::uint32_t> modelMeshIndex;
    std::optional<AnimationPlayback> animation;
    std::optional<AnimationLocomotion> locomotion;
    std::vector<AnimationMarker> animationMarkers;
    // 同じ ID の不変定義を共有する。再生位置とパラメーターの実行値は各 Object が持つ
    std::shared_ptr<const AnimationController> controller;

    /// @brief 読み直した Controller はポインターが異なるため保存値を比較する
    [[nodiscard]] bool operator==(const SceneMeshDescriptor &a_other) const
    {
        return assetId == a_other.assetId && modelMeshIndex == a_other.modelMeshIndex &&
               animation == a_other.animation && locomotion == a_other.locomotion &&
               animationMarkers == a_other.animationMarkers &&
               (controller == a_other.controller ||
                (controller && a_other.controller && *controller == *a_other.controller));
    }
};

/// @brief 保存用 Material の永続参照。描画テーブルの一時番号は含めない
struct SceneMaterialDescriptor final
{
    std::string assetId;
    // Mesh を持たない投影用 Object の Transform を投影範囲として使う
    bool isDecal = false;

    /// @brief 配置元から変更した Material 設定を判定する
    [[nodiscard]] bool operator==(const SceneMaterialDescriptor &) const = default;
};

/// @brief Model の Slot ID をキーに、Object 固有の Material 参照を保持する
struct SceneMaterialSlotOverride final
{
    std::string slotId;
    std::string materialAssetId;

    /// @brief 同じ Slot の参照先を比較する
    [[nodiscard]] bool operator==(const SceneMaterialSlotOverride &) const = default;
};

enum class SceneColliderShape : std::uint8_t
{
    Box,
    Sphere,
    Capsule,
    Mesh,
    Box2D,
};

/// @brief Scene 単位の衝突形状。オフセットと寸法は Object のローカル座標で保存する
struct SceneColliderDescriptor final
{
    SceneColliderShape shape = SceneColliderShape::Box;
    math::float3 halfExtents{0.5f, 0.5f, 0.5f};
    math::float3 offset{};
    float radius = 0.5f;
    // Capsule の両端の球を除いた円柱の半分の高さ
    float halfHeight = 0.5f;
    bool isTrigger = false;
    std::uint8_t layer = 0;
    // 高速通過を調べる Sensor だけが追加の Sweep を要求する
    bool continuousTrigger = false;
    std::uint32_t triggerLayers = ~std::uint32_t{0};

    /// @brief Inspector が変更前と等しい値の履歴を作らないために保存項目を比較する
    [[nodiscard]] bool operator==(const SceneColliderDescriptor &) const noexcept = default;
};

enum class SceneRigidBodyMotion : std::uint8_t
{
    Static,
    Kinematic,
    Dynamic,
};

/// @brief Collider に付随する剛体の保存設定。物理 Backend の実体や速度を保持しない
struct SceneRigidBodyDescriptor final
{
    SceneRigidBodyMotion motion = SceneRigidBodyMotion::Dynamic;
    float mass = 1.0f;
    bool useGravity = true;

    /// @brief Inspector が変更前と等しい値の履歴を作らないために保存項目を比較する
    [[nodiscard]] bool operator==(const SceneRigidBodyDescriptor &) const noexcept = default;
};

/// @brief Scene 全体に適用する環境光の保存値。色は線形 RGB として扱う
struct SceneAmbientLightDescriptor final
{
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 0.2f;

    /// @brief Editor が同じ設定を履歴に積まないよう保存値を比較する
    [[nodiscard]] bool operator==(const SceneAmbientLightDescriptor &) const noexcept = default;
};

/// @brief Scene 全体の背景に使う Cubemap の永続 ID と表示設定
struct SceneSkyboxDescriptor final
{
    std::string textureAssetId;
    float rotationRadians = 0.0f;
    float intensity = 1.0f;
    bool isDiffuseIblEnabled = false;
    float diffuseIblIntensity = 1.0f;
    // 製品用 Scene の Cook 時にだけ HDR Cubemap から生成する
    std::optional<diffuseIblCoefficients> cookedDiffuseIbl;
    bool isSpecularIblEnabled = false;
    float specularIblIntensity = 1.0f;
    bool hasCookedSpecularIbl = false;

    /// @brief Undo の履歴に変化のない設定を追加しないための比較
    [[nodiscard]] bool operator==(const SceneSkyboxDescriptor &a_other) const noexcept = default;
};

/// @brief 点光源の保存値。位置は同じ Object の Transform を使用し、範囲は World 単位とする
struct ScenePointLightDescriptor final
{
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    float range = 4.0f;
    bool castsShadow = false;

    /// @brief Editor が同じ設定を履歴に積まないよう保存値を比較する
    [[nodiscard]] bool operator==(const ScenePointLightDescriptor &) const noexcept = default;
};

/// @brief 平行光源の保存値。光は Object の回転が指す Local -Z 方向へ進む
struct SceneDirectionalLightDescriptor final
{
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    bool castsShadow = false;

    /// @brief Editor が同じ設定を履歴に積まないよう保存値を比較する
    [[nodiscard]] bool operator==(const SceneDirectionalLightDescriptor &) const noexcept = default;
};

/// @brief スポットライトの保存値。Local -Z の周囲の半角を Degree、範囲を World 単位で持つ
struct SceneSpotLightDescriptor final
{
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    float range = 4.0f;
    float innerAngleDegrees = 15.0f;
    float outerAngleDegrees = 30.0f;
    bool castsShadow = false;

    /// @brief Editor が同じ設定を履歴に積まないよう保存値を比較する
    [[nodiscard]] bool operator==(const SceneSpotLightDescriptor &) const noexcept = default;
};

/// @brief 保存した半角から照明で使う内角・外角の Cosine に変換した所有値
struct SpotLightAngleCosines final
{
    float inner;
    float outer;
};

/// @brief GPU に渡す値で内角と外角を区別できる場合だけ Cosine を返す
[[nodiscard]] std::optional<SpotLightAngleCosines> spot_light_angle_cosines(float a_innerDegrees,
                                                                         float a_outerDegrees) noexcept;

/// @brief 保存と Inspector 入力に同じ角度の制約を適用する
[[nodiscard]] inline bool is_valid_spot_light_angles(float a_innerDegrees, float a_outerDegrees) noexcept
{
    return spot_light_angle_cosines(a_innerDegrees, a_outerDegrees).has_value();
}

/// @brief Scene ごとに再生・停止する音源。空 ID は音源未割り当てを表す
struct SceneAudioSourceDescriptor final
{
    std::string clipAssetId;
    float volume = 1.0f;
    bool playOnStart = true;
    bool isLooping = true;
    AudioSourceSettings settings;

    /// @brief Editor が同じ設定を履歴に積まないよう保存値を比較する
    [[nodiscard]] bool operator==(const SceneAudioSourceDescriptor &) const noexcept = default;
};

/// @brief Effect Asset の永続参照と起動時の一回再生を保持する
struct SceneEffectDescriptor final
{
    std::string effectAssetId;
    bool playOnStart = true;

    /// @brief Inspector が同じ設定を履歴に積まないよう保存値を比較する
    [[nodiscard]] bool operator==(const SceneEffectDescriptor &) const noexcept = default;
};

/// @brief 単一 Component の識別子。元と配置先の各 Object 内で同じ種類の枠が対応する
enum class PrefabComponentKind
{
    Transform,
    Camera,
    Mesh,
    Material,
    Collider,
    RigidBody,
    PointLight,
    DirectionalLight,
    SpotLight,
    AudioSource,
    Effect,
    LineRenderer,
    GameUi,
    Navigation,
    Spline,
};

/// @brief 同じ型を複数付けられる Script は、各 Object 内の割り当て ID で照合する
struct PrefabScriptLink final
{
    std::string sourceId;
    std::string placedId;

    /// @brief 並べ替え後も同じ割り当てを指すか比較する
    [[nodiscard]] bool operator==(const PrefabScriptLink &) const = default;
};

/// @brief 配置時の対応を所有する。配置先 ID はこの記録を持つ Object の objectId
/// 削除後も元の枠を保持する。現在の有無は Object の各 Component と Script の instanceId で判定する
struct PrefabObjectLink final
{
    std::string placementId;
    std::string prefabId;
    std::string sourceObjectId;
    std::vector<PrefabComponentKind> components;
    std::vector<PrefabScriptLink> scripts;

    // 配置・最終更新時の原本を配置内で共有する。子だけが残っても差分を判定できる
    std::shared_ptr<const PrefabRevision> baseline;

    /// @brief 保存・再読込で配置時の対応が保たれたか比較する
    [[nodiscard]] bool operator==(const PrefabObjectLink &a_other) const;
};

/// @brief Scene 内で永続 ID を持つ保存用 Object。Runtime Handle や GPU 所有値を含めない
struct SceneObjectDescriptor final
{
    std::string objectId;
    std::string name;
    bool isActive = true;
    // Scene::create は旧データの空値も既定 Transform に補完する
    std::optional<math::floatTransform> transform{math::floatTransform{}};
    std::optional<SceneCameraDescriptor> camera;
    std::optional<SceneMeshDescriptor> mesh;
    std::vector<ScriptDescriptor> scripts;
    std::optional<SceneMaterialDescriptor> material;
    std::optional<std::string> parentObjectId;
    std::optional<SceneColliderDescriptor> collider;
    std::optional<SceneRigidBodyDescriptor> rigidBody;
    // 配置元 Prefab の永続 ID。配置した Object の名前や Transform は Scene が所有する
    std::optional<std::string> prefabSourceId;
    std::optional<ScenePointLightDescriptor> pointLight;
    std::optional<SceneAudioSourceDescriptor> audioSource;
    std::vector<SceneMaterialSlotOverride> materialSlotOverrides;
    std::optional<SceneDirectionalLightDescriptor> directionalLight;
    std::optional<SceneSpotLightDescriptor> spotLight;
    std::optional<SceneEffectDescriptor> effect;
    // 端点は Object の Local 座標。World 座標への変換は Render Data の生成時に行う
    std::optional<RenderLine> line;
    std::optional<GameUiElement> gameUi;
    std::optional<NavigationSettings> navigation;
    std::optional<SceneSplineDescriptor> spline;
    // v7 の prefabSourceId は元のルートだけに残す。v29 の配置情報は子にも所有させる
    std::optional<PrefabObjectLink> prefabLink;
};

/// @brief .cuescene の所有データ。Script は v2、Material は v3、親参照は v4、追加 Property 型は v5 以上で保存する
/// 物理設定は v6、Prefab の配置元は v7、ライトは v8、音源は v9、Material Slot は v10 以上で保存する
/// Model の Mesh は v11、平行光源は v12、影は v13〜v16、Effect は v17、SkyBox と IBL は v18〜v20
/// 経路の制御点と閉路設定は Scene v27、Prefab v20 以上で保存する
/// Timeline は Scene v28 以上のヘッダー、Prefab の配置対応は v29 以上の Object に保存する
/// 配置時の Prefab の基準値は Scene v30 以上のヘッダーで共有する
struct SceneDescriptor final
{
    std::uint32_t formatVersion = 1;
    std::string sceneId;
    std::string name;
    std::vector<SceneObjectDescriptor> objects;
    std::optional<SceneAmbientLightDescriptor> ambientLight;
    std::optional<SceneSkyboxDescriptor> skybox;
    AudioMixerSettings audioMixer;
    // Scene の静的地形を Bake した復元データ。空のときは実行時に構築する
    std::string navigationBake;
    std::vector<SceneTimeline> timelines;
    // Variant 原本だけが継承元の配置を 1 組指定する。同じ Prefab の通常の配置とは区別する
    std::string prefabBasePlacementId;
};

/// @brief Pack の索引は組み込み Mesh を除き、追加 Scene の描画準備には環境用 Cubemap も含める
enum class SceneDependencyUsage
{
    Pack,
    Streaming,
};

/// @brief 検証済みで不変の Scene 定義を所有する。World / Editor / File Handle は保持しない
/// 借用は破棄・Move・代入まで有効。公開後の読み取り・Serialize は複数 Thread から利用できる
class Scene final
{
  public:
    static constexpr std::size_t k_maxFileBytes = k_maxSceneAssetBytes;

    /// @brief 不足する Transform を補い、全 ID・名前・Component を検証する。失敗では部分 Scene を公開しない
    [[nodiscard]] static Result<Scene> create(SceneDescriptor a_descriptor);
    /// @brief UTF-8 の .cuescene v1〜v30 を解釈し、入力から独立した所有値を返す
    [[nodiscard]] static Result<Scene> parse(std::string_view a_text);
    /// @brief .cuescene を抽象 FileSystem から上限付きで読む。CWD を変えず、FileSystem は呼出中だけ借用する
    [[nodiscard]] static Result<Scene> load(IFileSystem &a_files, const Path &a_file);
    /// @brief Pack の型付き ID から Scene を読み、索引の ID と依存先が本文に一致する場合だけ公開する
    /// Pack と ID は呼出中だけ借用する。同じ Pack の File 操作は呼出側で直列化する
    [[nodiscard]] static Result<Scene> load(const AssetPack &a_pack, const AssetId &a_id);
    /// @brief ResourceManager が取得した本文も、Pack の ID と直接依存を確認してから公開する
    /// 入力は呼出中だけ借用する。返された Scene は本文や索引の寿命に依存しない
    [[nodiscard]] static Result<Scene> parse_packed(std::span<const std::byte> a_bytes, const AssetId &a_id,
                                                    std::span<const AssetId> a_dependencies);
    /// @brief Scene または Prefab の直接依存を型付き ID ごとにまとめて返す。Script の動的参照は含めない
    /// 結果は Scene から独立して所有でき、失敗時は途中の一覧を返さない
    [[nodiscard]] Result<std::vector<AssetId>> direct_dependencies(SceneDependencyUsage a_usage) const;
    /// @brief round-trip 可能な UTF-8 を所有文字列で返す。外部出力はせず、保存側が replace_file を利用する
    [[nodiscard]] Result<std::string> serialize() const;
    /// @brief Scene が所有する永続設定を読み取り専用で借用する
    [[nodiscard]] const SceneDescriptor &descriptor() const noexcept;
    /// @brief Object の定義順で、検証済みの親の位置を借用する。親参照がない Scene では空
    [[nodiscard]] std::span<const std::optional<std::size_t>> parents() const noexcept;

  private:
    friend class Prefab;
    /// @brief Scene と Prefab の Object 本文を同じ永続化規則で書く
    [[nodiscard]] Result<std::string> serialize_objects(bool a_isPrefab) const;
    /// @brief 検証後の所有データだけを受け取る
    Scene(SceneDescriptor a_descriptor, std::vector<std::optional<std::size_t>> a_parents);
    SceneDescriptor m_descriptor;
    std::vector<std::optional<std::size_t>> m_parents;
};
} // namespace cue
