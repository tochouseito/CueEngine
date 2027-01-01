#pragma once

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

#include <Foundation/DisplaySettings.h>
#include <Foundation/GameInput.h>
#include <Foundation/Hardware.h>
#include <Foundation/Result.h>
#include <Script/Abi.h>
#include <Script/Components.h>
#include <Script/InputActionMap.h>
#include <Script/ScriptApi.h>
#include <ScriptData/ScriptData.h>

namespace cue
{
/// @brief 保存に成功した時点で置換済み。電源断耐性の確認は別に扱う
struct ScriptSaveOutcome final
{
    bool isDurabilityConfirmed = false;
};

class Behaviour;
class GameObjectRef;
class ScriptModule;
class ScriptTransform;
namespace detail
{
class ScriptTableAccess;
}

/// @brief Game View の左上を原点とする 0〜1 の矩形
struct GameUiRect final
{
    float x;
    float y;
    float width;
    float height;
};

/// @brief 表示用 RGBA は各成分 0〜1。透明度は a と部品全体の opacity を乗算する
struct UIColor final
{
    float r = 1, g = 1, b = 1, a = 1;

    /// @brief 外部に C++ オブジェクトのアドレスを渡さず ABI の値へ複写する
    [[nodiscard]] CueScriptUiColor abi() const noexcept { return {r, g, b, a}; }
};

/// @brief 複数の部品で再利用できる表示設定。寸法は 960×540 基準の論理画素
struct UIStyle final
{
    UIColor background{0.075f, 0.133f, 0.2f, 1};
    UIColor text{};
    UIColor border{};
    UIColor fill{0.275f, 0.792f, 0.655f, 1};
    float borderWidth = 0, radius = 0, padding = 8, opacity = 1;
};

/// @brief 物理 Ray のヒット。Entity の利用時は現在の Callback で resolve する
struct ScriptRayHit final
{
    CueScriptEntity entity{};
    math::float3 position{};
    math::float3 normal{};
    float distance = 0.0f;
};

/// @brief Layer 0〜31 を Mask の各 bit で指定する。既定では全 Layer の非 Trigger を検索
struct ScriptPhysicsFilter final
{
    std::uint32_t layers = ~std::uint32_t{0};
    bool includesTriggers = false;
};

/// @brief Object の Clip を開始する位置・速度・遷移時間・ループ設定
struct ScriptAnimationOptions final
{
    float startSeconds = 0.0f;
    float speed = 1.0f;
    float transitionSeconds = 0.0f;
    bool isLooping = true;
};

static_assert(static_cast<std::uint32_t>(ScriptAssetKind::Texture) == CUE_SCRIPT_ASSET_TEXTURE);
static_assert(static_cast<std::uint32_t>(ScriptAssetKind::Material) == CUE_SCRIPT_ASSET_MATERIAL);
static_assert(static_cast<std::uint32_t>(ScriptAssetKind::Model) == CUE_SCRIPT_ASSET_MODEL);

/// @brief CPU Asset の読込状態。Ready の値は GPU へ転送済みとは限らない
enum class ScriptAssetStatus : std::uint32_t
{
    Loading = CUE_SCRIPT_ASSET_LOADING,
    Ready = CUE_SCRIPT_ASSET_READY,
    Failed = CUE_SCRIPT_ASSET_FAILED,
    Cancelled = CUE_SCRIPT_ASSET_CANCELLED,
};

/// @brief Module 境界の Status を SDK 内の所有 Error に変換する
[[nodiscard]] Result<void> script_result(CueScriptStatus a_status);
/// @brief Module 境界へ渡す固定長 Status を作る。例外処理中も確保しない
[[nodiscard]] CueScriptStatus script_status(const Error &a_error) noexcept;
/// @brief ABI 境界の未処理例外を確保なしの Fatal に変換する
[[nodiscard]] CueScriptStatus script_exception_status() noexcept;

/// @brief Entity の非所有窓口。Callback 中だけ EngineApi を借用し、Component の生 Pointer を渡さない
/// 同じ World の Owner Thread でだけ利用する。Callback 後に保持して再利用してはならない
class GameObject final
{
  public:
    template <std::derived_from<Behaviour> T> class ScriptReference;

    /// @brief SDK の Module Adapter が検証済み API と Handle を束ねる
    GameObject(const CueScriptEngineApi &a_api, CueScriptEntity a_entity) noexcept;
    /// @brief この Thread で実行中の Script Callback からだけ借用できる Object を返す
    [[nodiscard]] static const GameObject *current() noexcept;
    /// @brief 保存用 Identity と異なる、Process 内の世代付き参照値を返す
    [[nodiscard]] CueScriptEntity handle() const noexcept;
    /// @brief World に照会して Handle の失効を調べる
    [[nodiscard]] Result<bool> is_alive() const;
    /// @brief ECS が所有する Transform の値を複写する
    [[nodiscard]] Result<math::floatTransform> transform() const;
    /// @brief ECS Component の値を複写する。SDK が公開する型を World の Owner Thread で取得する
    template <typename T>
        requires(std::same_as<T, math::floatTransform> || std::same_as<T, ScriptCamera> ||
                 std::same_as<T, ScriptMeshRenderer> || std::same_as<T, ScriptSpline>)
    [[nodiscard]] Result<T> get_component() const
    {
        if constexpr (std::same_as<T, math::floatTransform>)
        {
            return transform();
        }
        else if constexpr (std::same_as<T, ScriptCamera>)
        {
            return camera();
        }
        else if constexpr (std::same_as<T, ScriptSpline>)
        {
            return spline();
        }
        else
        {
            return mesh_renderer();
        }
    }
    /// @brief Transform の有限性を検証して World の正本へ反映する
    [[nodiscard]] Result<void> set_transform(const math::floatTransform &a_transform) const;
    /// @brief 同じ Scene Instance の Object を名前で検索する。欠損・複数一致は失敗とする
    [[nodiscard]] Result<GameObject> find_by_name(std::string_view a_name) const;
    /// @brief 指定 SceneInstance 内で名前を検索する。欠損・複数一致は失敗とする
    [[nodiscard]] Result<GameObject> find_by_name(CueScriptSceneInstance a_instance, std::string_view a_name) const;
    /// @brief 同じ Scene Instance 内を永続 Object ID で検索する
    [[nodiscard]] Result<GameObject> find_by_id(std::string_view a_id) const;
    /// @brief 指定した Scene Instance 内を永続 Object ID で検索する
    [[nodiscard]] Result<GameObject> find_by_id(CueScriptSceneInstance a_instance, std::string_view a_id) const;
    /// @brief Callback 中に世代付きハンドルを解決する。次の Callback まで保持できるのは Handle の値だけ
    [[nodiscard]] Result<GameObject> resolve(CueScriptEntity a_entity) const;
    /// @brief 対象が所属する Instance を返す。同じ Scene の別の実体を識別できる
    [[nodiscard]] Result<CueScriptSceneInstance> scene_instance() const;
    /// @brief 対象を World の唯一の Main Camera にする。無効な指定では前の選択を維持する
    [[nodiscard]] Result<void> set_main_camera() const;
    /// @brief Callback 中に現在の視点から対象へ指定秒数で切り替える。0 秒は即時、無効な指定では変更しない
    [[nodiscard]] Result<void> set_main_camera(double a_blendSeconds) const;
    /// @brief Callback 中にメインカメラを揺らす。戻り値は同じ World 内の再生 ID、カメラ未選択なら 0
    [[nodiscard]] Result<std::int32_t> play_camera_shake(math::float3 a_translation, math::float3 a_rotationDegrees,
                                                        double a_frequencyHz, double a_durationSeconds,
                                                        double a_decay = 1) const;
    /// @brief Callback 中に指定した揺れを停止する。ID 省略時のみ全停止する
    [[nodiscard]] Result<void> stop_camera_shake(std::optional<std::int32_t> a_id = std::nullopt) const;
    /// @brief World の Main Camera 選択を解除する
    [[nodiscard]] Result<void> clear_main_camera() const;
    /// @brief World の選択値を返す。未選択なら空の Entity Handle を返す
    [[nodiscard]] Result<CueScriptEntity> main_camera() const;
    /// @brief ゲームのメインカメラで左上原点の正規化座標を World 空間のレイに変換する
    [[nodiscard]] Result<ScriptCameraRay> screen_point_to_ray(math::float2 a_position) const;
    /// @brief World 空間の一点をゲームのメインカメラへ投影し、画面外も丸めずに返す
    [[nodiscard]] Result<ScriptScreenPoint> world_to_screen_point(math::float3 a_position) const;
    /// @brief Camera の投影設定を検証して置き換える
    [[nodiscard]] Result<void> set_camera(const ScriptCamera &a_camera) const;
    /// @brief Script / 描画対象として Entity の有効状態を設定する
    [[nodiscard]] Result<void> set_active(bool a_active) const;
    /// @brief World が保持する Entity 自身の有効状態を読み取る
    [[nodiscard]] Result<bool> is_active() const;
    /// @brief 同じ Scene に Transform 付き Object を予約する。構造確定後に ID から再取得する
    [[nodiscard]] Result<void> create_object(std::string_view a_id, std::string_view a_name) const;
    /// @brief Component の追加・削除を予約する。既存の借用値を Callback 中に失効させない
    template <typename T>
        requires(std::same_as<T, math::floatTransform> || std::same_as<T, ScriptCamera> ||
                 std::same_as<T, ScriptMeshRenderer>)
    [[nodiscard]] Result<void> change_component(bool a_add) const
    {
        constexpr auto k_kind = std::same_as<T, math::floatTransform> ? CUE_SCRIPT_COMPONENT_TRANSFORM
                               : std::same_as<T, ScriptCamera>        ? CUE_SCRIPT_COMPONENT_CAMERA
                                                                      : CUE_SCRIPT_COMPONENT_MESH_RENDERER;
        return change_component_by_kind(k_kind, a_add);
    }
    /// @brief 更新の確定境界で Entity を削除する。この呼出以降の検索対象からは外れる
    [[nodiscard]] Result<void> destroy() const;
    /// @brief 同じ Instance 内の親へ変更する。未指定ならルートに戻し、Local Transform を保つ
    [[nodiscard]] Result<void> set_parent(CueScriptEntity a_parent = {}) const;
    /// @brief 親の非所有 Handle を返す。ルートなら空の値を返す
    [[nodiscard]] Result<CueScriptEntity> parent() const;
    /// @brief 直近の World 同期で確定した World Transform を返す
    [[nodiscard]] Result<math::floatTransform> world_transform() const;
    /// @brief World の所有スレッドで最後に同期した経路の長さと閉路設定を値で返す
    [[nodiscard]] Result<ScriptSpline> spline() const;
    /// @brief 同期済みの World 距離で評価する。失効・未装着・非有限の距離は失敗し、配置を変更しない
    [[nodiscard]] Result<ScriptSplineSample> sample_spline(double a_distance) const;
    /// @brief 前回と今回の再生秒数で World 位置と移動範囲を取得する。名前を省略すると通過数は 0
    [[nodiscard]] Result<ScriptSplineTravel> travel_spline(double a_fromSeconds, double a_toSeconds,
                                                         std::string_view a_marker = {}) const;
    /// @brief 自身を除く物理 Body に World 空間の Ray を当て、最も近いヒットを返す
    [[nodiscard]] Result<std::optional<ScriptRayHit>> raycast(math::float3 a_origin, math::float3 a_direction,
                                                              float a_distance, bool a_includeTriggers = false) const;
    /// @brief 自身を除外し、Layer Mask 付きの Ray を World に当てる
    [[nodiscard]] Result<std::optional<ScriptRayHit>> raycast_filtered(math::float3 a_origin, math::float3 a_direction,
        float a_distance, ScriptPhysicsFilter a_filter) const;
    /// @brief 球を掃引し、最も近いヒットを返す。初期重なりでは距離 0
    [[nodiscard]] Result<std::optional<ScriptRayHit>> sphere_cast(math::float3 a_origin, float a_radius,
        math::float3 a_direction, float a_distance, ScriptPhysicsFilter a_filter = {}) const;
    /// @brief Y 軸に沿った Capsule を掃引する。半高は両端の半球を除く円柱部分の半分
    [[nodiscard]] Result<std::optional<ScriptRayHit>> capsule_cast(math::float3 a_origin, float a_radius,
        float a_halfHeight, math::float3 a_direction, float a_distance, ScriptPhysicsFilter a_filter = {}) const;
    /// @brief World 軸に沿った Box に重なる Entity を重複なく返す。使用時は現在の Callback で resolve する
    [[nodiscard]] Result<std::vector<CueScriptEntity>> overlap_box(math::float3 a_center, math::float3 a_halfExtents,
                                                                   ScriptPhysicsFilter a_filter = {}) const;
    /// @brief Dynamic Body の重心へ World 空間の力を次の物理 Tick で加える
    [[nodiscard]] Result<void> add_force(math::float3 a_force) const;
    /// @brief Dynamic Body の重心へ World 空間の力積を次の物理 Tick で加える
    [[nodiscard]] Result<void> add_impulse(math::float3 a_impulse) const;
    /// @brief Callback 中に対象 Mesh の Clip を開始する。遷移時間は現在の Clip とのクロスフェード
    [[nodiscard]] Result<void> play_animation(std::uint16_t a_clip, ScriptAnimationOptions a_options = {}) const;
    /// @brief Inspector で設定した移動アニメーションへ World 空間の速さを渡す
    [[nodiscard]] Result<void> set_animation_speed(float a_speed) const;
    /// @brief 共有定義を変更せず、この Object の Controller 入力だけを更新する
    [[nodiscard]] Result<void> set_animation_parameter(std::string_view a_name, CueScriptAnimationParameterKind a_kind,
                                                       double a_value) const;
    /// @brief Effect を先頭から再生する。Seed と外部パラメーターは維持する
    [[nodiscard]] Result<void> play_effect() const
    {
        return control_effect(CUE_SCRIPT_EFFECT_PLAY);
    }
    /// @brief Effect の時刻を一時停止し、現在の粒子と照明を維持する
    [[nodiscard]] Result<void> pause_effect() const
    {
        return control_effect(CUE_SCRIPT_EFFECT_PAUSE);
    }
    /// @brief Effect の一時停止を解除する。停止済みの再生には play_effect を使う
    [[nodiscard]] Result<void> resume_effect() const
    {
        return control_effect(CUE_SCRIPT_EFFECT_RESUME);
    }
    /// @brief Effect の表示を停止して時刻を先頭に戻す
    [[nodiscard]] Result<void> stop_effect() const
    {
        return control_effect(CUE_SCRIPT_EFFECT_STOP);
    }
    /// @brief Effect の再生位置を秒で設定する。途中で飛ばした音声は再生しない
    [[nodiscard]] Result<void> seek_effect(double a_seconds) const
    {
        return control_effect(CUE_SCRIPT_EFFECT_SEEK, a_seconds);
    }
    /// @brief Effect に 0 から 64 倍までの再生速度を設定する
    [[nodiscard]] Result<void> set_effect_speed(float a_speed) const
    {
        return control_effect(CUE_SCRIPT_EFFECT_SPEED, a_speed);
    }
    /// @brief 次の描画から使用する Effect の乱数 Seed を設定する
    [[nodiscard]] Result<void> set_effect_seed(std::uint32_t a_seed) const
    {
        return control_effect(CUE_SCRIPT_EFFECT_SEED, a_seed);
    }
    /// @brief この Effect の名前付きパラメーターを上書きする。名前は呼出中だけ借用する
    /// 子 Effect も含め、有効な入力名と大文字小文字まで一致しない場合は値を変更せず失敗する
    [[nodiscard]] Result<void> set_effect_parameter(std::string_view a_name, float a_value) const
    {
        return control_effect(CUE_SCRIPT_EFFECT_SET, a_value, a_name);
    }
    /// @brief この Effect の上書きだけを解除し、Asset の既定値に戻す
    /// 未定義の入力名は失敗する。定義済みで上書きのない入力は変更なしで成功する
    [[nodiscard]] Result<void> clear_effect_parameter(std::string_view a_name) const
    {
        return control_effect(CUE_SCRIPT_EFFECT_CLEAR, 0.0, a_name);
    }
    /// @brief 依存資源が揃うまで現在の Effect を保持する
    [[nodiscard]] Result<void> replace_effect(std::string_view a_assetId) const
    {
        return control_effect(CUE_SCRIPT_EFFECT_REPLACE, 0.0, a_assetId);
    }
    /// @brief 読込中の差し替えを取り消す。未要求の場合は何もしない
    [[nodiscard]] Result<void> cancel_effect_change() const
    {
        return control_effect(CUE_SCRIPT_EFFECT_CANCEL, 0.0);
    }
    /// @brief Callback 中に現在の表示要求を所有値で取得する
    [[nodiscard]] Result<DisplaySettings> display_settings() const;
    /// @brief Host が次の安全な境界で適用する表示変更を予約する
    [[nodiscard]] Result<void> set_display_settings(const DisplaySettings &a_display) const;
    /// @brief Callback 中だけ Host が最後に確定した対応状態を値で返す
    [[nodiscard]] Result<HardwareFeatureStatus> hardware_status(HardwareFeature a_feature) const;
    /// @brief 開始済みの Clip を現在位置で一時停止または再開する
    [[nodiscard]] Result<void> set_animation_playing(bool a_playing) const;
    /// @brief 開始済みの Clip の位置を変更し、進行中の遷移を解除する
    [[nodiscard]] Result<void> seek_animation(float a_seconds) const;
    /// @brief Scene の Game UI の値を読む。Button は押された Tick だけ 1 を返す
    [[nodiscard]] Result<float> ui_value() const;
    /// @brief Checkbox・Slider・Bar の表示値を 0〜1 の範囲で更新する
    [[nodiscard]] Result<void> set_ui_value(float a_value) const;
    /// @brief Script 実行中に自身の Agent に操作を伝え、状態番号を返す
    [[nodiscard]] Result<std::uint32_t> navigation(std::uint32_t a_operation, float a_x = 0, float a_y = 0,
                                                   float a_z = 0) const;
    /// @brief 現在の World の UI 文言だけを単一行 UTF-8 で更新する
    [[nodiscard]] Result<void> set_ui_text(std::string_view a_text) const;

    /// @brief 対象の Light または Line だけを更新する。値が無効なら既存値を保持する
    [[nodiscard]] Result<void> set_point_light(math::float3 a_color, float a_intensity, float a_range) const;
    [[nodiscard]] Result<void> set_directional_light(math::float3 a_color, float a_intensity) const;
    [[nodiscard]] Result<void> set_spot_light(math::float3 a_color, float a_intensity, float a_range,
                                              float a_inner, float a_outer) const;
    [[nodiscard]] Result<void> set_line(math::float3 a_start, math::float3 a_end, math::float3 a_color, float a_alpha) const;

    /// @brief 変更対象の現在の世代で非同期要求を開始・取消・照会する。負の Slot 番号を拒否する
    [[nodiscard]] Result<int> replace_model(const ModelRef &a_model) const;
    [[nodiscard]] Result<int> model_status() const;
    [[nodiscard]] Result<int> cancel_model_change() const;
    [[nodiscard]] Result<int> set_material_slot(int a_slot, const MaterialRef &a_material) const;
    [[nodiscard]] Result<int> clear_material_slot(int a_slot) const;
    [[nodiscard]] Result<int> material_slot_status(int a_slot) const;
    [[nodiscard]] Result<int> cancel_material_slot_change(int a_slot) const;
    /// @brief 所有 Thread の Callback 中に入力の読込、保存、既定値復元を同期実行する
    [[nodiscard]] Result<void> input_profile(InputProfileOperation a_operation, std::uint32_t a_player) const;
    /// @brief 個別 Object の線形 RGBA を設定する。空なら Material の値を使う
    [[nodiscard]] Result<void> set_base_color(std::optional<std::array<float, 4>> a_color) const;
    /// @brief 指定 Slot の名前付き定数にスカラーを設定する
    [[nodiscard]] Result<void> set_material_float(int a_slot, std::string_view a_name, float a_value) const;
    /// @brief 指定 Slot の名前付き定数に2 成分のベクトルを設定する
    [[nodiscard]] Result<void> set_material_vector(int a_slot, std::string_view a_name, math::float2 a_value) const;
    /// @brief 指定 Slot の名前付き定数に3 成分のベクトルを設定する
    [[nodiscard]] Result<void> set_material_vector(int a_slot, std::string_view a_name, math::float3 a_value) const;
    /// @brief 指定 Slot の名前付き定数に4 成分のベクトルを設定する
    [[nodiscard]] Result<void> set_material_vector(int a_slot, std::string_view a_name, math::float4 a_value) const;
    /// @brief 指定 Slot の名前付き定数に線形 RGBAを設定する
    [[nodiscard]] Result<void> set_material_color(int a_slot, std::string_view a_name, math::float4 a_value) const;
    /// @brief 指定 Slot の上書きを解除して保存済みの定数へ戻す
    [[nodiscard]] Result<void> clear_material_parameter(int a_slot, std::string_view a_name) const;
    /// @brief 所属 Scene で読込済みの Material を対象へ割り当てる
    [[nodiscard]] Result<void> set_material(CueScriptAssetRequest a_request) const;
    /// @brief 別 Scene を非同期で読み込み、World の更新境界で追加する要求を返す
    /// 呼出側 Script の所属 Scene が消えた場合は未公開の要求だけを取り消す
    [[nodiscard]] Result<CueScriptSceneRequest> load_scene(std::string_view a_id) const;
    /// @brief Prefab を非同期で準備し、独立した Instance として生成する要求を返す
    /// 未公開の要求は load_scene と同じ寿命を持つ
    [[nodiscard]] Result<CueScriptSceneRequest> spawn_prefab(std::string_view a_id) const;
    /// @brief Script の実行中に所属 Scene の Timeline を操作し、操作後の状態を値で返す
    [[nodiscard]] Result<CueScriptTimelineInfo> timeline(std::string_view a_id, std::uint32_t a_operation,
                                                        double a_value = 0, bool a_loop = false) const;
    /// @brief 呼び出し元の Scene が所有するプールを非同期に準備する。状態照会は scene_load_status を使う
    [[nodiscard]] Result<CueScriptSceneRequest> prepare_pool(std::string_view a_id, std::int32_t a_initial,
                                                            std::int32_t a_growth, std::int32_t a_maximum) const;
    /// @brief 準備完了後の枠数を World Owner 上で照会する
    [[nodiscard]] Result<CueScriptPoolInfo> pool_info(CueScriptSceneRequest a_request) const;
    /// @brief 待機中の個体のルートを借りる。準備中・空きなしでは空の Handle を返す
    [[nodiscard]] Result<CueScriptEntity> acquire_pool(CueScriptSceneRequest a_request) const;
    /// @brief 対象の親子全体を即時に失効させる。通常 Entity や二重返却は false
    [[nodiscard]] Result<bool> return_to_pool(CueScriptEntity a_target) const;
    /// @brief 要求の進行状態を待機せずに取得する。Ready の後に loaded_scene を使用できる
    [[nodiscard]] Result<ScriptAssetStatus> scene_load_status(CueScriptSceneRequest a_request) const;
    /// @brief 準備が完了した Scene または Prefab の実体を返す。未完了や失敗時は診断を返す
    [[nodiscard]] Result<CueScriptSceneInstance> loaded_scene(CueScriptSceneRequest a_request) const;
    /// @brief 公開前の要求を取消する。公開後の実体には unload_scene を使う
    [[nodiscard]] Result<void> cancel_scene_load(CueScriptSceneRequest a_request) const;
    /// @brief 指定 Instance を更新境界で World から外す。別 Instance の参照は保つ
    [[nodiscard]] Result<void> unload_scene(CueScriptSceneInstance a_instance) const;
    /// @brief Host の診断窓口へ通知する。ABI 28 以降は同期呼出の最も内側の Script が発信元になる
    [[nodiscard]] Result<void> report(std::uint32_t a_severity, std::string_view a_text) const;

    /// @brief World Owner の Callback で現在の Project の保存済み番号を昇順で取得する
    [[nodiscard]] Result<std::vector<std::uint32_t>> list_save_slots() const;
    /// @brief 保存内容を所有値で返す。未保存なら nullopt、読み込み失敗なら Error
    [[nodiscard]] Result<std::optional<std::vector<std::byte>>> load_slot(std::uint32_t a_slot) const;
    /// @brief 呼出中だけデータを借用して同期保存する。置換に失敗した場合は元の内容を維持する
    [[nodiscard]] Result<ScriptSaveOutcome> save_slot(std::uint32_t a_slot, std::span<const std::byte> a_data) const;
    /// @brief 保存済みの番号だけを削除する。未保存なら false
    [[nodiscard]] Result<bool> remove_slot(std::uint32_t a_slot) const;
    /// @brief update 中にだけ、所有 Runtime へその Tick の表示要素を渡す
    /// Button の場合は Game View で押された Tick だけ true を返す
    /// UTF-8 で 1024 バイトを超える文字列や不正な UTF-8 は登録せずに失敗する
    /// 改行は表示用のコピーだけで空白に置換し、同じ提出位置の連続した警告を抑制する
    [[nodiscard]] Result<bool> submit_game_ui(std::uint32_t a_kind, GameUiRect a_rect, std::string_view a_text,
                                              float a_fraction = 0.0f, const UIStyle *a_style = nullptr) const;
    /// @brief update 中だけ装飾を複写する。既存の UI 入力枠には影響しない
    [[nodiscard]] Result<void> draw_ui(const CueScriptUiShape &a_shape) const;
    /// @brief 更新中に閉じた多角形の頂点を複写する。線幅 0 は塗りつぶし
    [[nodiscard]] Result<void> draw_polygon(std::span<const math::float2> a_points, UIColor a_color, float a_thickness,
                                            std::uint32_t a_layer) const;
    /// @brief 更新中に画像の表示情報を複写する。未割り当ての TextureRef は描画しない
    [[nodiscard]] Result<void> draw_image(GameUiRect a_rect, const TextureRef &a_texture, UIColor a_color,
                                          float a_degrees, math::float2 a_pivot, std::array<float, 4> a_slices,
                                          std::uint32_t a_layer) const;

    /// @brief 現在の Simulation 更新の入力を複写する。同じ Callback 中は繰り返して同じ状態を取得できる
    [[nodiscard]] Result<GameInputFrame> input() const;
    /// @brief 実行 Session が所有する Action の状態を取得する。未知の名前は Error を返す
    [[nodiscard]] Result<InputActionState> try_input_action(std::string_view a_name) const;
    /// @brief 指定 Slot の物理入力を Session 内で置換する。Project の既定設定は書き換えない
    [[nodiscard]] Result<void> try_rebind_input(std::string_view a_name, std::size_t a_slot,
                                               inputActionControl a_control) const;

    /// @brief 現在の Script の Scene から Asset を要求し、待機せずに参照 ID を取得する
    /// 同じ Asset の読込を共有する。参照 ID は別の Callback でも所属 Scene の生存中は使える
    [[nodiscard]] Result<CueScriptAssetRequest> request_asset(std::string_view a_id, ScriptAssetKind a_kind) const;
    /// @brief 現在の Scene の先読みを登録する。通常要求と同じ読込を共有し、Scene の破棄時に参照を解放する
    /// 上限到達や取消は呼出側が扱う。参照には既存の状態確認・解放 API を使う
    [[nodiscard]] Result<CueScriptAssetRequest> prefetch_asset(std::string_view a_id, ScriptAssetKind a_kind) const;
    /// @brief 所属 Scene の参照について、CPU での読込状態を待機せず取得する
    [[nodiscard]] Result<ScriptAssetStatus> asset_status(CueScriptAssetRequest a_request) const;
    /// @brief 自分の要求を取り消し、他の Scene が持つ参照と読込を維持する
    /// 参照 ID は Cancelled の確認に使える。明示解放または Scene の破棄で失効する
    [[nodiscard]] Result<void> cancel_asset(CueScriptAssetRequest a_request) const;
    /// @brief 所属 Scene の参照を破棄し、以後は同じ参照 ID を拒否する
    [[nodiscard]] Result<void> release_asset(CueScriptAssetRequest a_request) const;
    /// @brief 同じ Scene で CPU 読込済みの Texture を、この Object の Base Color に指定する
    /// 適用後は Object が参照を保持する。描画用の切替は GPU 転送完了後に反映する
    [[nodiscard]] Result<void> set_base_color_texture(CueScriptAssetRequest a_request) const;
    /// @brief この Object の Texture 指定を外し、元の Material の Base Color Texture に戻す
    [[nodiscard]] Result<void> clear_base_color_texture() const;

    /// @brief 起動済みの T を同じ Game Module 内で借用して同期実行する
    /// World の Owner Thread 専用。Behaviour と対象 GameObject は Callback 中のみ有効
    /// 同じ型が複数ある場合は a_instanceId で割当を指定する。Callback の所有値と失敗は呼出側へ返る
    template <std::derived_from<Behaviour> T, typename Callback>
    [[nodiscard]] auto with_script(Callback &&a_callback, std::string_view a_instanceId = {}) const
    {
        if constexpr (std::invocable<Callback, T &, GameObject &>)
        {
            auto object = *this;
            return invoke_script<T>(std::forward<Callback>(a_callback), a_instanceId, object);
        }
        else
        {
            return invoke_script<T>(std::forward<Callback>(a_callback), a_instanceId);
        }
    }

  private:
    friend class Behaviour;
    friend class GameObjectRef;
    friend class ScriptModule;
    friend class ScriptTransform;
    friend class detail::ScriptTableAccess;
    /// @brief Callback の有効範囲で Effect 操作を追加 ABI へ変換する
    [[nodiscard]] Result<void> control_effect(std::uint32_t a_action, double a_value = 0.0,
                                              std::string_view a_name = {}) const;
    static constexpr std::size_t k_maxCallDepth = 32;

    /// @brief World の時間と更新番号を同期呼出に引き継ぐ。開始・停止はゼロ
    struct UpdateContext final
    {
        std::chrono::nanoseconds deltaTime{};
        std::uint64_t tick = 0;
    };

    /// @brief Game Module 内の現在の呼出を保持し、入れ子から戻ると前の呼出を復元する
    class CallbackScope final
    {
      public:
        /// @brief 対象 Script に所属 Entity と時間を呼出中だけ公開する
        CallbackScope(Behaviour &a_script, const GameObject &a_object, UpdateContext a_update) noexcept;
        /// @brief 例外を含む全経路で外側の呼出を復元する
        ~CallbackScope();
        /// @brief この呼出の最初の暗黙書き込み失敗を保持する
        void remember(Result<void> a_result);
        /// @brief 入れ子の呼出を含め、この Thread 上の最も内側の Callback を返す
        [[nodiscard]] static CallbackScope *current() noexcept { return s_current; }
        /// @brief 同じ Entity の複数の Script を区別するため、実行中の割当の Token を返す
        [[nodiscard]] CueScriptInstance instance_token() const noexcept;
        /// @brief 明示的な失敗を優先し、成功時には記録された失敗も確認する
        template <typename T> [[nodiscard]] Result<T> finish(Result<T> a_result)
        {
            if (a_result.has_value() && m_error)
            {
                return Result<T>::failure(std::move(*m_error));
            }
            return a_result;
        }

        const GameObject &object;
        const UpdateContext update;

      private:
        friend class GameObjectRef;
        Behaviour &m_script;
        CallbackScope *m_previousScript;
        CallbackScope *m_previousModule;
        CallbackScope *m_previousOnThread;
        std::optional<Error> m_error;
        static thread_local CallbackScope *s_current;
    };

    // この Table は SDK 内だけで借用する。型情報や Behaviour を C ABI へ渡さない
    struct ScriptAccess final
    {
        void *context;
        std::size_t *callDepth;
        Result<Behaviour *> (*find)(void *, const GameObject &, const std::type_info &, std::string_view);
        CallbackScope *callback = nullptr;
    };

    class CallScope final
    {
      public:
        /// @brief 同期呼出の再帰を Game Module 内の深さとして記録する
        explicit CallScope(std::size_t &a_depth) noexcept : m_depth(a_depth) { ++m_depth; }
        /// @brief 例外経路でも元の深さに戻す
        ~CallScope() { --m_depth; }

      private:
        std::size_t &m_depth;
    };

    /// @brief SDK の Module Adapter だけが C++ Script の参照解決を追加する
    GameObject(const CueScriptEngineApi &a_api, CueScriptEntity a_entity, ScriptAccess *a_access) noexcept;
    /// @brief World が所有する値へ一度の ABI 呼出で変更を適用する
    [[nodiscard]] Result<void> change_transform(const CueScriptTransformChange &a_change) const;
    /// @brief 旧 Engine API の Table を読み越さず、型を固定幅の番号で渡す
    [[nodiscard]] Result<void> change_component_by_kind(std::uint32_t a_kind, bool a_add) const;
    /// @brief Component の投影設定を値へ変換する
    [[nodiscard]] Result<ScriptCamera> camera() const;
    /// @brief Component の Asset ID を値へ変換する
    [[nodiscard]] Result<ScriptMeshRenderer> mesh_renderer() const;
    /// @brief 効果音の ID と個別音量を現在の Callback の音声サービスへ渡す
    [[nodiscard]] Result<void> play_sound(std::string_view a_clipId, float a_gain) const;
    /// @brief 実行 Session が所有する Mixer の音量設定を音声サービスへ渡す
    [[nodiscard]] Result<void> set_audio_volume(ScriptAudioBus a_bus, float a_volume) const;
    /// @brief Callback 中に自身の音源を制御する。割り当てがない場合は失敗する
    [[nodiscard]] Result<void> control_audio_source(std::uint32_t a_operation, float a_gain = 1.0f) const;

    [[nodiscard]] Result<void> set_visual(const CueScriptVisual &a_visual) const;
    [[nodiscard]] Result<int> visual_asset(int a_slot, CueScriptReplacement a_operation, std::string_view a_id = {}) const;
    /// @brief 古い ABI の Table を超えて読まず、現在の Asset 操作の利用可否を返す
    [[nodiscard]] bool has_asset_api() const noexcept;
    /// @brief ABI v9 の追加 Table が利用できるかを確認する
    [[nodiscard]] bool has_world_api() const noexcept;
    /// @brief 旧 Module の ABI 末尾を読み越さないようにする
    [[nodiscard]] bool has_pool_api() const noexcept;
    /// @brief Scene と Prefab の要求入口を共有する
    [[nodiscard]] Result<CueScriptSceneRequest> submit_scene(std::string_view a_id, bool a_isPrefab) const;
    /// @brief Scene 所属と戻り値を検証し、選択した優先度の入口に ID を渡す
    [[nodiscard]] Result<CueScriptAssetRequest> submit_asset(std::string_view a_id, ScriptAssetKind a_kind,
                                                             bool a_isPrefetch) const;
    /// @brief 別 Entity の窓口を使う場合も、呼び出している Script の Scene を資源の所有先にする
    [[nodiscard]] CueScriptEntity asset_owner() const noexcept;
    /// @brief 再帰の上限を検証し、型と割当を Module 内で解決する
    [[nodiscard]] Result<Behaviour *> find_script(const std::type_info &a_type, std::string_view a_instanceId) const;
    template <typename T> struct CallbackResult
    {
        using resultType = Result<T>;
        using valueType = T;
    };

    template <typename T> struct CallbackResult<Result<T>> : CallbackResult<T>
    {
    };

    /// @brief Module 内で解決した実体を借用し、Callback の所有値・失敗を Result にまとめる
    template <typename T, typename Callback, typename... Args>
    [[nodiscard]] auto invoke_script(Callback &&a_callback, std::string_view a_instanceId, Args &...a_args) const
    {
        using Return = std::invoke_result_t<Callback, T &, Args &...>;
        using Traits = CallbackResult<Return>;
        using Output = typename Traits::resultType;
        static_assert(!std::is_reference_v<Return> && !std::is_pointer_v<typename Traits::valueType> &&
                      !std::same_as<typename Traits::valueType, GameObject>);
        auto target = find_script(typeid(T), a_instanceId);
        if (!target.has_value())
        {
            return Output::failure(*target.try_error());
        }
        auto *script = dynamic_cast<T *>(*target.try_value());
        if (!script)
        {
            return Output::failure({ErrorCategory::InvalidState, "GameObject.with_script.type"});
        }
        CallScope scope(*m_access->callDepth);
        CallbackScope callback(*script, *this, m_access->callback->update);
        if constexpr (std::same_as<Return, void>)
        {
            std::invoke(std::forward<Callback>(a_callback), *script, a_args...);
            return callback.finish(Output::success());
        }
        else if constexpr (std::same_as<Return, Output>)
        {
            return callback.finish(std::invoke(std::forward<Callback>(a_callback), *script, a_args...));
        }
        else
        {
            return callback.finish(Output::success(std::invoke(std::forward<Callback>(a_callback), *script, a_args...)));
        }
    }

    const CueScriptEngineApi &m_api;
    CueScriptEntity m_entity;
    ScriptAccess *m_access;
};

/// @brief 名前で解決した Script を、対象の Callback Context で同期呼出する窓口
/// Game Module を借用する。取得した Owner Thread の Script Callback 中だけ利用する
/// 実体の Pointer は保持せず、呼出時に世代と割当の有効性を再検証する
template <std::derived_from<Behaviour> T>
class GameObject::ScriptReference final : public ScriptApiMethods<T, ScriptReference<T>>
{
  public:
    /// @brief 呼出の窓口を Callback 外へコピーさせない
    ScriptReference(const ScriptReference &) = delete;
    /// @brief 異なる検索結果で窓口を上書きさせない
    ScriptReference &operator=(const ScriptReference &) = delete;

    /// @brief 検索時に起動済み Script を解決できたか返す
    [[nodiscard]] explicit operator bool() const noexcept { return m_target.has_value(); }
    /// @brief 検索失敗の Error を借用する。有効期間はこの窓口の寿命まで
    [[nodiscard]] const Error *try_error() const & noexcept { return m_target.try_error(); }
    /// @brief 一時の窓口から失効する Pointer を取得させない
    const Error *try_error() const && = delete;

    /// @brief 対象 Script の Member 関数を同期実行し、返り値または失敗を Result で返す
    template <typename Method, typename... Args>
        requires(std::is_member_function_pointer_v<Method> && std::invocable<Method, T &, Args...>)
    [[nodiscard]] auto call(Method a_method, Args &&...a_args) const
    {
        using Output = typename CallbackResult<std::invoke_result_t<Method, T &, Args...>>::resultType;
        const auto *target = m_target.try_value();
        if (!target)
        {
            return Output::failure(*m_target.try_error());
        }
        if (a_method == nullptr)
        {
            return Output::failure({ErrorCategory::InvalidArgument, "ScriptReference.call.method"});
        }
        return invoke([&](T &a_script) -> decltype(auto)
                      { return std::invoke(a_method, a_script, std::forward<Args>(a_args)...); });
    }

    /// @brief 生成された公開関数を対象の Callback Context で同期実行し、戻り値を Result にまとめる
    /// 同じ Game Module の Owner Thread 専用。対象の世代・割当・再帰上限を毎回検証する
    /// 対象が送出した cue::Error も Result に変換し、呼出側で処理できるようにする
    template <typename Callback>
        requires std::invocable<Callback, T &>
    [[nodiscard]] auto invoke(Callback &&a_callback) const
    {
        using Output = typename CallbackResult<std::invoke_result_t<Callback, T &>>::resultType;
        const auto *target = m_target.try_value();
        if (!target)
        {
            return Output::failure(*m_target.try_error());
        }
        // 検索時の EngineApi を持ち越さず、現在の Callback が借用する Table から対象を復元する
        const auto *caller = target->access->callback;
        if (!caller || caller->object.m_entity.world != target->entity.world)
        {
            return Output::failure({ErrorCategory::InvalidState, "ScriptReference.call.context"});
        }
        const GameObject object(caller->object.m_api, target->entity, target->access);
        try
        {
            return object.with_script<T>([&](T &a_script) -> decltype(auto)
            {
                return std::invoke(std::forward<Callback>(a_callback), a_script);
            }, target->instanceId);
        }
        catch (const Error &error)
        {
            return Output::failure(error);
        }
    }

  private:
    friend class Behaviour;
    struct Target final
    {
        ScriptAccess *access;
        CueScriptEntity entity;
        std::string instanceId;
    };
    /// @brief 検索済みの Entity と割当 ID を保持する
    ScriptReference(const GameObject &a_object, std::string_view a_instanceId)
        : m_target(Result<Target>::success({a_object.m_access, a_object.m_entity, std::string(a_instanceId)}))
    {
    }
    /// @brief 検索時の Error を所有する
    explicit ScriptReference(Error a_error) : m_target(Result<Target>::failure(std::move(a_error)))
    {
    }

    Result<Target> m_target;
};
} // namespace cue
