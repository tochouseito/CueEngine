#pragma once

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

#include <Foundation/EffectEvent.h>
#include <Foundation/Hardware.h>
#include <Foundation/Result.h>
#include <Script/AsyncRequests.h>
#include <Script/CallFrame.h>
#include <Script/DataTable.h>
#include <Script/GameObject.h>
#include <Script/GameObjectRef.h>
#include <Script/Require.h>
#include <Script/ScriptTransform.h>
#include <ScriptData/ScriptData.h>

namespace cue
{
class ManagedPageQueue;
template <typename... Args> class ScriptEvent;

/// @brief 固定 Tick 後の接触通知。other は非所有で Exit では失効している場合がある
struct ScriptCollision final
{
    GameObjectRef other;
    bool isTrigger = false;
};

enum class ScriptTimelineAction : std::int32_t
{
    Trigger,
    Enter,
    Leave,
    Restore,
};

enum class ScriptTimelineKind : std::int32_t
{
    Signal,
    SpawnPrefab,
    Camera,
    Audio,
    Effect,
};

/// @brief 通過したイベントの値。ゲーム側で文字列を保持できるよう ABI から複写する
struct ScriptTimelineEvent final
{
    std::string timelineId;
    std::string eventId;
    std::string trackId;
    std::string targetId;
    std::string name;
    double position;
    ScriptTimelineAction action;
    ScriptTimelineKind kind;
};

/// @brief ゲーム側で継承する実行単位。生成・破棄は Game Module、呼出順は ScriptSystem が管理する
/// Callback は World の Owner Thread 上で直列実行する。GameObject の借用を Member に保持しない
class Behaviour
{
  public:
    /// @brief Module が生成した Instance にだけ購読を紐付ける
    Behaviour() = default;
    /// @brief Instance の購読を複製しない
    Behaviour(const Behaviour &) = delete;
    /// @brief Instance の購読を複製しない
    Behaviour &operator=(const Behaviour &) = delete;
    /// @brief Game Module 側で派生 Instance を破棄する
    virtual ~Behaviour() = default;
    /// @brief 生成時に一度だけ照会する。Native では非同期要求の進行を含む全入口を既定で有効にする
    [[nodiscard]] virtual std::uint32_t callback_mask() const noexcept { return CUE_SCRIPT_ALL_CALLBACKS; }
    /// @brief 既定値と個別設定を受け取った後、最初の start の直前に一度だけ呼ぶ
    virtual void awake() {}
    /// @brief 最初の更新より前に初期化する。失敗後は stop で部分初期化を回収する
    virtual void start()
    {
    }
    /// @brief 初期化の完了後と再有効化時に呼ばれ、現在の Instance へ Event を購読できる
    /// 同じ更新で開始する対象の start は完了済み。ほかの Instance の on_enable は未実行の場合がある
    virtual void on_enable()
    {
    }
    /// @brief 有効状態から離れるときに呼ばれる。Module は通知を止め、on_enable の購読を先に解放する
    virtual void on_disable()
    {
    }
    /// @brief シミュレーションの各固定 Tick で通常の更新より前に呼ぶ
    virtual void fixed_update() {}
    /// @brief 所属 Entity と時間を基底クラスから取得して更新する。イベントのみの型では省略できる
    virtual void update() {}
    /// @brief 物理および接触通知を終えた固定 Tick の末尾で呼ぶ
    virtual void late_update() {}
    /// @brief ゲームへの入力捕捉の変化を受け取る
    virtual void on_application_focus(bool /*a_hasFocus*/) {}
    /// @brief 入力を手放したときと復帰したときに通知する。シミュレーション自体の進行は Host が決める
    virtual void on_application_pause(bool /*a_isPaused*/) {}
    /// @brief 開始済みの Instance の停止時、終了処理の後に一度だけ呼ぶ
    virtual void on_destroy() {}
    /// @brief 同じ Object の再生中の Clip がイベントを通過した順に受け取る
    virtual void on_animation_event(std::uint32_t /*a_clip*/, std::uint32_t /*a_eventId*/)
    {
    }
    /// @brief 自身の Effect の再生終了または差し替え結果を受け取る
    virtual void on_effect_event(EffectEvent /*a_reason*/)
    {
    }
    /// @brief 同じ Scene の演出を順番に受け取る。参照は Callback 中だけ有効
    virtual void on_timeline_event(const ScriptTimelineEvent &)
    {
    }
    /// @brief 形状の組が接触・重複を開始した Tick の物理更新後に受け取る
    virtual void OnCollisionEnter(const ScriptCollision &)
    {
    }
    /// @brief 前回の Tick から続く接触・重複を物理更新後に受け取る
    virtual void OnCollisionStay(const ScriptCollision &)
    {
    }
    /// @brief 接触・重複が終わったことを受け取る。破棄済みの相手は other が false になる
    virtual void OnCollisionExit(const ScriptCollision &)
    {
    }
    /// @brief Trigger 専用入口がない従来の型は Collision 入口で重複を受け取る
    virtual void OnTriggerEnter(const ScriptCollision &a_event) { OnCollisionEnter(a_event); }
    /// @brief Trigger との重複が続いた Tick の通知を受け取る
    virtual void OnTriggerStay(const ScriptCollision &a_event) { OnCollisionStay(a_event); }
    /// @brief Trigger との重複が終わった通知を受け取る
    virtual void OnTriggerExit(const ScriptCollision &a_event) { OnCollisionExit(a_event); }
    /// @brief 開始した Instance を一度だけ停止する。部分初期化の回収も担当する
    [[nodiscard]] virtual Result<void> stop(GameObject &)
    {
        return Result<void>::success();
    }
    /// @brief 登録済みの設定値を受け取る。既定は公開 Property のない Behaviour として拒否する
    [[nodiscard]] virtual Result<void> set_property(std::string_view, const ScriptPropertyValue &)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Behaviour.property_missing"});
    }
  protected:
    /// @brief Script の実行中にだけ Engine の任意計測フックを渡す。単体実行でも例外位置を記録する
    [[nodiscard]] ScriptCallFrame script_frame(std::string_view a_name, std::string_view a_path,
                                               std::uint32_t a_line) const noexcept
    {
        return ScriptCallFrame(m_callback ? &m_callback->object.m_api : nullptr, m_instanceToken, a_name, a_path, a_line);
    }

    /// @brief 生成した OnDisable が Module 所有の返却キューを借用する。直接生成した場合は同期で返す
    [[nodiscard]] ManagedPageQueue *managed_page_queue() const noexcept
    {
        return m_managedPages;
    }

    /// @brief 自分の Entity を操作する非所有の窓口を返す。Owner Thread の現在の Callback 内だけで使う
    /// Callback 外では取得を拒否する。取得に成功しても Entity の生存は is_alive() で確認する
    [[nodiscard]] Result<GameObject> self() const
    {
        if (!m_callback)
        {
            return Result<GameObject>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        }
        return Result<GameObject>::success(m_callback->object);
    }
    /// @brief 現在の Callback で自分を操作する。Callback 外の使用は Script の失敗として扱う
    [[nodiscard]] GameObject game_object() const { return script::require(self()); }
    /// @brief この Script の所属 Entity を、直接操作できる参照として返す
    [[nodiscard]] GameObjectRef game_object_ref() const { return GameObjectRef(self()); }
    /// @brief 自分の Script の診断を Host に届ける。配送の失敗は Script 実行境界へ伝える
    void report(std::uint32_t a_severity, std::string_view a_message) const
    {
        script::require(game_object().report(a_severity, a_message));
    }

    /// @brief 現在の Project の保存済み番号を昇順で取得する。失敗は Script 実行境界へ伝える
    [[nodiscard]] std::vector<std::uint32_t> list_save_slots() const
    {
        return script::require(game_object().list_save_slots());
    }

    /// @brief 未保存なら nullopt。読み込み失敗を処理する場合は game_object().load_slot を使う
    [[nodiscard]] std::optional<std::vector<std::byte>> load_slot(std::uint32_t a_slot) const
    {
        return script::require(game_object().load_slot(a_slot));
    }

    /// @brief World Owner の Callback 中に同期保存する。データ形式と版の管理はゲームが担当する
    ScriptSaveOutcome save_slot(std::uint32_t a_slot, std::span<const std::byte> a_data) const
    {
        return script::require(game_object().save_slot(a_slot, a_data));
    }

    /// @brief 保存を削除する。既に未保存なら false、失敗は Script 実行境界へ伝える
    bool remove_slot(std::uint32_t a_slot) const
    {
        return script::require(game_object().remove_slot(a_slot));
    }

    /// @brief 現在の表示設定を取得する。変更待ちなら最後に予約した値を返す
    [[nodiscard]] DisplaySettings display_settings() const
    {
        return script::require(game_object().display_settings());
    }

    /// @brief 実行中の表示設定を予約する。Play では Game View だけを変更する
    void set_display_settings(const DisplaySettings &a_display) const
    {
        script::require(game_object().set_display_settings(a_display));
    }

    /// @brief World Owner の Callback で機能の対応可否と実効状態を調べる。非対応も正常な値として返す
    [[nodiscard]] HardwareFeatureStatus hardware_status(HardwareFeature a_feature) const
    {
        return script::require(game_object().hardware_status(a_feature));
    }

    /// @brief 割り当て済み効果音の再生を予約する。World Owner 上の Callback 中にだけ使う
    /// 音源の読込完了を待たず、要求時の失敗は現在の Script 実行境界へ伝える
    void play_sound(const AudioRef &a_clip, float a_gain = 1.0f) const
    {
        script::require(game_object().play_sound(a_clip.id, a_gain));
    }

    /// @brief 実行中の Session の音量を設定する。値は 0〜1 で、永続化はゲーム側が行う
    /// World Owner 上の Callback 中にだけ使い、失敗は現在の Script 実行境界へ伝える
    void set_audio_volume(ScriptAudioBus a_bus, float a_volume) const
    {
        script::require(game_object().set_audio_volume(a_bus, a_volume));
    }

    /// @brief 再生中でも自身の音源を先頭から再生し直す
    void play_audio_source() const { script::require(game_object().control_audio_source(1)); }

    /// @brief 自身の音源だけを停止する。同じクリップの別の音源には影響しない
    void stop_audio_source() const { script::require(game_object().control_audio_source(2)); }

    /// @brief 自身の音量を 0〜1 の範囲で設定する。バスの音量は別に適用される
    void set_audio_source_volume(float a_gain) const
    {
        script::require(game_object().control_audio_source(3, a_gain));
    }

    /// @brief 自身の Agent にワールド座標で目標地点を指定する
    void navigate_to(float a_x, float a_y, float a_z) const
    {
        (void)script::require(game_object().navigation(1, a_x, a_y, a_z));
    }

    /// @brief 経路の追従を中止し、現在位置で停止する
    void stop_navigation() const
    {
        (void)script::require(game_object().navigation(2));
    }

    /// @brief 直前の経路更新結果を取得する。現在の Script での新規要求は Pending になる
    [[nodiscard]] int navigation_status() const
    {
        return static_cast<int>(script::require(game_object().navigation(0)));
    }

    /// @brief 自身を除く最も近い物理 Body のヒットを調べる
    [[nodiscard]] std::optional<ScriptRayHit> raycast(math::float3 a_origin, math::float3 a_direction,
                                                      float a_distance, bool a_includeTriggers = false) const
    {
        return script::require(game_object().raycast(a_origin, a_direction, a_distance, a_includeTriggers));
    }

    /// @brief 指定 Layer の Body に Ray を当て、ヒットがなければ空を返す
    [[nodiscard]] std::optional<ScriptRayHit> raycast_filtered(math::float3 a_origin, math::float3 a_direction,
        float a_distance, ScriptPhysicsFilter a_filter) const
    {
        return script::require(game_object().raycast_filtered(a_origin, a_direction, a_distance, a_filter));
    }

    /// @brief 球を掃引し、停止位置の判断に使う最初のヒットを返す
    [[nodiscard]] std::optional<ScriptRayHit> sphere_cast(math::float3 a_origin, float a_radius,
        math::float3 a_direction, float a_distance, ScriptPhysicsFilter a_filter = {}) const
    {
        return script::require(game_object().sphere_cast(a_origin, a_radius, a_direction, a_distance, a_filter));
    }

    /// @brief Y 軸に沿った Capsule を掃引する。半高は円柱部分の半分
    [[nodiscard]] std::optional<ScriptRayHit> capsule_cast(math::float3 a_origin, float a_radius, float a_halfHeight,
        math::float3 a_direction, float a_distance, ScriptPhysicsFilter a_filter = {}) const
    {
        return script::require(game_object().capsule_cast(a_origin, a_radius, a_halfHeight,
                                                           a_direction, a_distance, a_filter));
    }

    /// @brief 自身を除き、World 軸に沿った Box と重なる Entity を返す
    [[nodiscard]] std::vector<CueScriptEntity> overlap_box(math::float3 a_center, math::float3 a_halfExtents,
                                                          ScriptPhysicsFilter a_filter = {}) const
    {
        return script::require(game_object().overlap_box(a_center, a_halfExtents, a_filter));
    }

    /// @brief 移動アニメーションへメートル毎秒の速さを渡す
    void set_animation_speed(float a_speed) const
    {
        script::require(game_object().set_animation_speed(a_speed));
    }

    /// @brief Blend の軸や遷移条件に使う実数を設定する
    void set_animation_float(std::string_view a_name, float a_value) const
    {
        script::require(game_object().set_animation_parameter(a_name, CUE_SCRIPT_ANIMATION_FLOAT, a_value));
    }
    /// @brief 全ビットを保持したまま整数を Controller に渡す
    void set_animation_int(std::string_view a_name, std::int32_t a_value) const
    {
        script::require(game_object().set_animation_parameter(a_name, CUE_SCRIPT_ANIMATION_INT, a_value));
    }
    /// @brief 明示的に変更するまで維持する真偽値を設定する
    void set_animation_bool(std::string_view a_name, bool a_value) const
    {
        script::require(game_object().set_animation_parameter(a_name, CUE_SCRIPT_ANIMATION_BOOL, a_value ? 1.0 : 0.0));
    }
    /// @brief 一度だけ消費される遷移要求を立てる
    void set_animation_trigger(std::string_view a_name) const
    {
        script::require(game_object().set_animation_parameter(a_name, CUE_SCRIPT_ANIMATION_TRIGGER, 1.0));
    }
    /// @brief 消費前の遷移要求を取り下げる
    void reset_animation_trigger(std::string_view a_name) const
    {
        script::require(game_object().set_animation_parameter(a_name, CUE_SCRIPT_ANIMATION_TRIGGER, 0.0));
    }

    /// @brief Effect を先頭から再生する。Seed と外部パラメーターは維持する
    void play_effect() const
    {
        script::require(game_object().play_effect());
    }
    /// @brief 読込が完了した更新境界で新しい再生へ切り替える
    void replace_effect(std::string_view a_assetId) const
    {
        script::require(game_object().replace_effect(a_assetId));
    }
    /// @brief Inspector の Effect 欄で指定した永続 ID を解決する
    void replace_effect(const EffectRef &a_asset) const
    {
        replace_effect(a_asset.id);
    }
    /// @brief 再生中の定義に触れず、準備中の要求だけを取り消す
    void cancel_effect_change() const
    {
        script::require(game_object().cancel_effect_change());
    }
    /// @brief Effect の時刻を一時停止し、現在の粒子と照明を維持する
    void pause_effect() const
    {
        script::require(game_object().pause_effect());
    }
    /// @brief Effect の一時停止を解除する。停止済みの再生には play_effect を使う
    void resume_effect() const
    {
        script::require(game_object().resume_effect());
    }
    /// @brief Effect の表示を停止して時刻を先頭に戻す
    void stop_effect() const
    {
        script::require(game_object().stop_effect());
    }
    /// @brief Effect の再生位置を秒で設定する。途中で飛ばした音声は再生しない
    void seek_effect(double a_seconds) const
    {
        script::require(game_object().seek_effect(a_seconds));
    }
    /// @brief Effect に 0 から 64 倍までの再生速度を設定する
    void set_effect_speed(float a_speed) const
    {
        script::require(game_object().set_effect_speed(a_speed));
    }
    /// @brief 次の描画から使用する Effect の乱数 Seed を設定する
    void set_effect_seed(std::uint32_t a_seed) const
    {
        script::require(game_object().set_effect_seed(a_seed));
    }
    /// @brief この Effect の名前付きパラメーターを上書きする。名前は呼出中だけ借用する
    void set_effect_parameter(std::string_view a_name, float a_value) const
    {
        script::require(game_object().set_effect_parameter(a_name, a_value));
    }
    /// @brief この Effect の上書きだけを解除し、Asset の既定値に戻す
    void clear_effect_parameter(std::string_view a_name) const
    {
        script::require(game_object().clear_effect_parameter(a_name));
    }

    /// @brief 自身の Dynamic Body に World 空間の力を加える
    void add_force(math::float3 a_force) const
    {
        script::require(game_object().add_force(a_force));
    }

    /// @brief 自身の Dynamic Body に World 空間の力積を加える
    void add_impulse(math::float3 a_impulse) const
    {
        script::require(game_object().add_impulse(a_impulse));
    }

    /// @brief 自身の Mesh に指定の Clip を再生する
    void play_animation(std::uint16_t a_clip, ScriptAnimationOptions a_options = {}) const
    {
        script::require(game_object().play_animation(a_clip, a_options));
    }

    /// @brief 現在位置のまま再生を一時停止または再開する
    void set_animation_playing(bool a_playing) const
    {
        script::require(game_object().set_animation_playing(a_playing));
    }

    /// @brief 現在の Clip の再生位置を秒で指定する
    void seek_animation(float a_seconds) const
    {
        script::require(game_object().seek_animation(a_seconds));
    }

    /// @brief update 中に装飾を提出する。画像の手前、部品の奥で layer が大きいほど前面。同層は後勝ち
    void ui_rect(GameUiRect a_rect, UIColor a_color, std::uint32_t a_layer = 0) const
    {
        script::require(game_object().draw_ui({CUE_SCRIPT_UI_RECT, {a_rect.x, a_rect.y, a_rect.width, a_rect.height},
                                               a_color.abi(), 0, a_layer}));
    }

    /// @brief 内側へ指定した論理画素幅の枠を描く。装飾はクリックを遮らない
    void ui_rect_outline(GameUiRect a_rect, UIColor a_color, float a_thickness, std::uint32_t a_layer = 0) const
    {
        script::require(game_object().draw_ui({CUE_SCRIPT_UI_OUTLINE, {a_rect.x, a_rect.y, a_rect.width, a_rect.height},
                                               a_color.abi(), a_thickness, a_layer}));
    }

    /// @brief 左上原点の正規化された両端を結ぶ。画面外へ伸びた部分は表示領域で切り取る
    void ui_draw_line(math::float2 a_start, math::float2 a_end, UIColor a_color, float a_thickness,
                      std::uint32_t a_layer = 0) const
    {
        script::require(game_object().draw_ui({CUE_SCRIPT_UI_LINE, {a_start.x, a_start.y, a_end.x, a_end.y},
                                               a_color.abi(), a_thickness, a_layer}));
    }

    /// @brief 頂点列は更新中に複写し、自動で閉じる。太さ 0 は塗りつぶし、正値は輪郭の論理画素幅
    void ui_polygon(std::span<const math::float2> a_points, UIColor a_color, float a_thickness = 0,
                    std::uint32_t a_layer = 0) const
    {
        script::require(game_object().draw_polygon(a_points, a_color, a_thickness, a_layer));
    }

    /// @brief 正規化矩形内の Pivot を中心に時計回りの度数で画像を回転する。色は乗算
    void ui_image(GameUiRect a_rect, const TextureRef &a_texture, UIColor a_color = {}, float a_degrees = 0,
                  math::float2 a_pivot = {0.5f, 0.5f}, std::uint32_t a_layer = 0) const
    {
        script::require(game_object().draw_image(a_rect, a_texture, a_color, a_degrees, a_pivot, {}, a_layer));
    }

    /// @brief 更新中の画像の四辺を元画像の画素で指定する。領域不足時は対向する辺を比例縮小する
    void ui_nine_slice(GameUiRect a_rect, const TextureRef &a_texture, float a_left, float a_top, float a_right,
                       float a_bottom, UIColor a_color = {}, std::uint32_t a_layer = 0) const
    {
        script::require(game_object().draw_image(a_rect, a_texture, a_color, 0, {0.5f, 0.5f},
                                                 {a_left, a_top, a_right, a_bottom}, a_layer));
    }

    /// @brief update で指定した単一行の文字列を、その Tick の Game View に重ねる
    void ui_label(GameUiRect a_rect, std::string_view a_text) const
    {
        (void)script::require(game_object().submit_game_ui(CUE_SCRIPT_UI_LABEL, a_rect, a_text));
    }

    /// @brief Game View でボタンが押された更新だけ true を返す
    [[nodiscard]] bool ui_button(GameUiRect a_rect, std::string_view a_text) const
    {
        return script::require(game_object().submit_game_ui(CUE_SCRIPT_UI_BUTTON, a_rect, a_text));
    }

    /// @brief HP などの 0〜1 の割合をゲーム画面に表示する
    void ui_bar(GameUiRect a_rect, float a_fraction) const
    {
        (void)script::require(game_object().submit_game_ui(CUE_SCRIPT_UI_BAR, a_rect, {}, a_fraction));
    }

    /// @brief 表示値とともにスタイルを複写し、呼出後の変更から切り離す
    void ui_label(GameUiRect a_rect, std::string_view a_text, const UIStyle &a_style) const
    {
        (void)script::require(game_object().submit_game_ui(CUE_SCRIPT_UI_LABEL, a_rect, a_text, 0, &a_style));
    }

    /// @brief スタイルを変更しても押下判定は従来の矩形と提出順を維持する
    [[nodiscard]] bool ui_button(GameUiRect a_rect, std::string_view a_text, const UIStyle &a_style) const
    {
        return script::require(game_object().submit_game_ui(CUE_SCRIPT_UI_BUTTON, a_rect, a_text, 0, &a_style));
    }

    /// @brief バーの進捗部はスタイルの fill を使う
    void ui_bar(GameUiRect a_rect, float a_fraction, const UIStyle &a_style) const
    {
        (void)script::require(game_object().submit_game_ui(CUE_SCRIPT_UI_BAR, a_rect, {}, a_fraction, &a_style));
    }
    /// @brief 更新と接触通知では固定 Tick の時間を返す。ほかの Callback ではゼロ
    [[nodiscard]] std::chrono::nanoseconds delta_time() const noexcept
    {
        return m_callback ? m_callback->update.deltaTime : std::chrono::nanoseconds{};
    }
    /// @brief 現在の更新時間を秒単位の float で返す。更新時間がないときは 0
    [[nodiscard]] float delta_time_seconds() const noexcept
    {
        return std::chrono::duration<float>(delta_time()).count();
    }
    /// @brief 現在の World 更新番号を返す。開始・停止など更新番号のない Callback では 0
    [[nodiscard]] std::uint64_t update_tick() const noexcept
    {
        return m_callback ? m_callback->update.tick : 0;
    }
    /// @brief 現在の更新で使うゲーム入力を所有値で取得する
    /// 開始・停止のコールバックでは押下や移動のない状態を返す
    [[nodiscard]] Result<GameInputFrame> input() const
    {
        if (!m_callback)
        {
            return Result<GameInputFrame>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        }
        return m_callback->object.input();
    }
    /// @brief 名前付き入力を読み、設定されていない場合などに呼出側で Error を処理できるようにする
    [[nodiscard]] Result<InputActionState> try_input_action(std::string_view a_name) const
    {
        if (!m_callback)
        {
            return Result<InputActionState>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        }
        return m_callback->object.try_input_action(a_name);
    }
    /// @brief 軸と押下・解放を一度に取得し、未登録の名前は Script の失敗として扱う
    [[nodiscard]] InputActionState input_action(std::string_view a_name) const
    {
        return script::require(try_input_action(a_name));
    }
    /// @brief 一軸の入力値を返す。名前が未登録なら Script の失敗として扱う
    [[nodiscard]] float input_axis(std::string_view a_name) const { return input_vector(a_name).x; }
    /// @brief 二軸の入力値を返す。名前が未登録なら Script の失敗として扱う
    [[nodiscard]] math::float2 input_vector(std::string_view a_name) const
    {
        return input_action(a_name).value;
    }
    /// @brief ボタンの保持状態を返す。名前が未登録なら Script の失敗として扱う
    [[nodiscard]] bool input_button_down(std::string_view a_name) const
    {
        return input_action(a_name).isDown;
    }
    /// @brief 当該更新の押下を返す。名前が未登録なら Script の失敗として扱う
    [[nodiscard]] bool input_button_pressed(std::string_view a_name) const
    {
        return input_action(a_name).wasPressed;
    }
    /// @brief 当該更新の解放を返す。名前が未登録なら Script の失敗として扱う
    [[nodiscard]] bool input_button_released(std::string_view a_name) const
    {
        return input_action(a_name).wasReleased;
    }
    /// @brief Session 内の入力を変更する。設定画面から失敗を処理できるようにする
    [[nodiscard]] Result<void> try_rebind_input(std::string_view a_name, std::size_t a_slot,
                                               inputActionControl a_control) const
    {
        if (!m_callback)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        }
        return m_callback->object.try_rebind_input(a_name, a_slot, a_control);
    }
    /// @brief Session 内の入力を変更し、失敗時は Script の実行境界へ伝える
    void rebind_input(std::string_view a_name, std::size_t a_slot, inputActionControl a_control) const
    {
        script::require(try_rebind_input(a_name, a_slot, a_control));
    }
    /// @brief 読込・保存エラーでは設定画面を継続し、原因をゲームと Editor のログに返す
    bool apply_input_profile(InputProfileOperation a_operation, std::uint32_t a_player) const
    {
        auto applied = game_object().input_profile(a_operation, a_player);
        if (!applied.has_value())
        {
            report(1, applied.try_error()->operation);
        }
        return applied.has_value();
    }
    /// @brief 自分の Component を Callback 中に所有値として取得する
    template <typename T> [[nodiscard]] Result<T> get_component() const
    {
        if (!m_callback)
        {
            return Result<T>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        }
        return m_callback->object.get_component<T>();
    }
    /// @brief 自分と同じ Scene Instance 内の Object を Callback 中だけ借用する
    [[nodiscard]] Result<GameObject> find_by_name(std::string_view a_name) const
    {
        if (!m_callback)
        {
            return Result<GameObject>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        }
        return m_callback->object.find_by_name(a_name);
    }
    /// @brief 同じ Scene の永続 Object ID を解決する。Inspector の ScriptObjectRef に使える
    [[nodiscard]] Result<GameObject> find_by_id(std::string_view a_id) const
    {
        if (!m_callback)
        {
            return Result<GameObject>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        }
        return m_callback->object.find_by_id(a_id);
    }
    /// @brief 所属する Scene 内の名前を解決し、存在しなければ無効な参照にする
    [[nodiscard]] GameObjectRef find_object(std::string_view a_name) const
    {
        return GameObjectRef(find_by_name(a_name));
    }
    /// @brief Inspector が保存した Object ID を現在の Scene Instance で解決する
    [[nodiscard]] GameObjectRef find_object(const ScriptObjectRef &a_object) const
    {
        return GameObjectRef(find_by_id(a_object.id));
    }
    /// @brief World が選択している Camera の操作窓口を返す。未選択時は無効な参照になる
    [[nodiscard]] CameraRef main_camera() const
    {
        const auto object = game_object();
        auto camera = object.main_camera();
        if (const auto *error = camera.try_error())
        {
            return CameraRef(Result<GameObject>::failure(*error));
        }
        return CameraRef(object.resolve(camera.take_value()));
    }
    /// @brief 現在の World のメインカメラ選択を解除する
    void clear_main_camera() const { script::require(game_object().clear_main_camera()); }
    /// @brief 同じ Scene に対象がある場合だけ切り替え、Camera や秒数の不正は通常通り通知する
    void try_set_main_camera(std::string_view a_name, double a_blendSeconds = 0) const
    {
        auto camera = find_by_name(a_name);
        if (camera.has_value())
        {
            script::require(camera.try_value()->set_main_camera(a_blendSeconds));
        }
    }
    /// @brief 自身の Camera を World の Main Camera として選ぶ
    [[nodiscard]] Result<void> set_main_camera() const
    {
        if (!m_callback)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        }
        return m_callback->object.set_main_camera();
    }
    /// @brief 現在の Scene に Asset の非同期要求を登録する。参照 ID は次の Callback でも利用できる
    [[nodiscard]] Result<CueScriptAssetRequest> request_asset(std::string_view a_id, ScriptAssetKind a_kind) const
    {
        if (!m_callback)
            return Result<CueScriptAssetRequest>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        return m_callback->object.request_asset(a_id, a_kind);
    }
    /// @brief 現在の Scene が後で使う Asset を通常要求より低い優先度で先読みする
    [[nodiscard]] Result<CueScriptAssetRequest> prefetch_asset(std::string_view a_id, ScriptAssetKind a_kind) const
    {
        if (!m_callback)
        {
            return Result<CueScriptAssetRequest>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        }
        return m_callback->object.prefetch_asset(a_id, a_kind);
    }
    /// @brief 所属 Scene の Asset が CPU 上で利用可能か、失敗・取消を含めて待機せず確認する
    [[nodiscard]] Result<ScriptAssetStatus> asset_status(CueScriptAssetRequest a_request) const
    {
        if (!m_callback)
            return Result<ScriptAssetStatus>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        return m_callback->object.asset_status(a_request);
    }
    /// @brief 所属 Scene の要求を取り消す。他の要求が同じ Asset を待っている場合は読込を続ける
    [[nodiscard]] Result<void> cancel_asset(CueScriptAssetRequest a_request) const
    {
        if (!m_callback)
            return Result<void>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        return m_callback->object.cancel_asset(a_request);
    }
    /// @brief 所属 Scene が保有する参照を解放する。解放しなかった参照は Scene の破棄時に回収する
    [[nodiscard]] Result<void> release_asset(CueScriptAssetRequest a_request) const
    {
        if (!m_callback)
            return Result<void>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        return m_callback->object.release_asset(a_request);
    }
    /// @brief CPU 読込済みの Texture を自身へ適用し、描画は GPU 転送の完了を待って切り替える
    [[nodiscard]] Result<void> set_base_color_texture(CueScriptAssetRequest a_request) const
    {
        if (!m_callback)
            return Result<void>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        return m_callback->object.set_base_color_texture(a_request);
    }
    /// @brief 自身の Texture 指定を外して元の Material へ戻す
    [[nodiscard]] Result<void> clear_base_color_texture() const
    {
        if (!m_callback)
            return Result<void>::failure({ErrorCategory::InvalidState, "Behaviour.callback_context"});
        return m_callback->object.clear_base_color_texture();
    }
    /// @brief 追加 Scene の公開を予約する。要求番号は実行中の World 内だけで使う
    [[nodiscard]] CueScriptSceneRequest load_scene(const ScriptSceneRef &a_scene) const
    {
        return script::require(game_object().load_scene(a_scene.id));
    }
    /// @brief 同じ Prefab から生成した実体も要求ごとに独立して操作する
    [[nodiscard]] CueScriptSceneRequest spawn_prefab(const ScriptPrefabRef &a_prefab) const
    {
        return script::require(game_object().spawn_prefab(a_prefab.id));
    }
    /// @brief 待機せずに Scene または Prefab の公開状態を取得する
    [[nodiscard]] ScriptAssetStatus scene_status(CueScriptSceneRequest a_request) const
    {
        return script::require(game_object().scene_load_status(a_request));
    }
    /// @brief 公開前の要求を取り消す。Ready の実体は unload_scene で解放する
    void cancel_scene_load(CueScriptSceneRequest a_request) const
    {
        script::require(game_object().cancel_scene_load(a_request));
    }
    /// @brief 公開済み要求から世代付きの実体を引き直して破棄を予約する
    void unload_scene(CueScriptSceneRequest a_request) const
    {
        const auto object = game_object();
        script::require(object.unload_scene(script::require(object.loaded_scene(a_request))));
    }
    /// @brief 自分の所属する Scene または Prefab の破棄を予約する
    void unload_current_scene() const
    {
        const auto object = game_object();
        script::require(object.unload_scene(script::require(object.scene_instance())));
    }
    /// @brief Scene の非同期準備と公開を要求し、完了をこの Script の Update で受け取る
    [[nodiscard]] ScriptSceneRequest load_scene_async(const ScriptSceneRef &a_ref, scriptSceneReady a_ready,
                                                       scriptAsyncError a_failed = {})
    {
        return m_asyncRequests.load_scene(game_object(), a_ref, std::move(a_ready), std::move(a_failed));
    }
    /// @brief Prefab を独立した実体として生成し、完了をこの Script の Update で受け取る
    [[nodiscard]] ScriptSceneRequest spawn_prefab_async(const ScriptPrefabRef &a_ref, scriptSceneReady a_ready,
                                                        scriptAsyncError a_failed = {})
    {
        return m_asyncRequests.spawn_prefab(game_object(), a_ref, std::move(a_ready), std::move(a_failed));
    }
    /// @brief Asset の CPU 読み込みを要求する。要求参照は完了通知後に Engine が回収する
    [[nodiscard]] ScriptAssetRequest request_asset_async(const ScriptAssetRef &a_ref, ScriptAssetKind a_kind,
                                                        scriptAssetReady a_ready = {}, scriptAsyncError a_failed = {})
    {
        return m_asyncRequests.request_asset(game_object(), a_ref.id, a_kind, std::move(a_ready), std::move(a_failed),
                                             false);
    }
    /// @brief 通常の要求より低い優先度で Asset を先読みし、結果を同じ更新経路で受け取る
    [[nodiscard]] ScriptAssetRequest prefetch_asset_async(const ScriptAssetRef &a_ref, ScriptAssetKind a_kind,
                                                         scriptAssetReady a_ready = {}, scriptAsyncError a_failed = {})
    {
        return m_asyncRequests.request_asset(game_object(), a_ref.id, a_kind, std::move(a_ready), std::move(a_failed),
                                             true);
    }
    /// @brief 型付き Asset を要求し、この Behaviour の Update で読込結果を借用する
    template <ScriptAssetKind Kind>
        requires(is_loadable_script_asset_kind(Kind))
    [[nodiscard]] ScriptAssetRequest load_asset_async(const AssetRef<Kind> &a_ref,
        std::type_identity_t<std::function<void(const LoadedAsset<Kind> &)>> a_ready = {},
        scriptAsyncError a_failed = {})
    {
        return m_asyncRequests.request_asset(game_object(), a_ref.id, Kind, adapt_asset_ready<Kind>(std::move(a_ready)),
                                             std::move(a_failed), false);
    }
    /// @brief 型から読み込み種別を決め、Handle が生存している間は CPU の先読み結果を保持する
    template <ScriptAssetKind Kind>
        requires(is_loadable_script_asset_kind(Kind))
    [[nodiscard]] ScriptAssetPrefetch prefetch_asset_async(const AssetRef<Kind> &a_ref,
        std::type_identity_t<std::function<void(const LoadedAsset<Kind> &)>> a_ready = {},
        scriptAsyncError a_failed = {})
    {
        return m_asyncRequests.prefetch_asset(game_object(), a_ref.id, Kind, adapt_asset_ready<Kind>(std::move(a_ready)),
                                              std::move(a_failed));
    }
    /// @brief 開始前に読込済みのテーブルを現在の World で検証する。ID 欠損や型違いは Error を送出する
    template <ScriptAssetKind Kind>
        requires(is_script_table_kind(Kind))
    [[nodiscard]] auto open_table(const AssetRef<Kind> &a_ref) const
    {
        using rowType = typename detail::ScriptTableTraits<Kind>::rowType;
        const auto object = game_object();
        (void)script::require(detail::ScriptTableAccess::read(object, a_ref.id, Kind, {}));
        return ScriptTable<rowType>(a_ref.id, object.handle().world);
    }
    /// @brief 同じ Scene Instance の Object 名で起動済みの T を解決する
    /// Owner Thread の現在の Callback 中だけ利用する。同じ型の割当が複数ある場合は ID を指定する
    template <std::derived_from<Behaviour> T>
    [[nodiscard]] GameObject::ScriptReference<T> find_script_by_name(std::string_view a_name,
                                                                    std::string_view a_instanceId = {}) const
    {
        auto object = find_by_name(a_name);
        if (!object.has_value())
        {
            return GameObject::ScriptReference<T>(std::move(*object.try_error()));
        }
        const auto &target = *object.try_value();
        auto script = target.find_script(typeid(T), a_instanceId);
        if (!script.has_value())
        {
            return GameObject::ScriptReference<T>(std::move(*script.try_error()));
        }
        return GameObject::ScriptReference<T>(target, a_instanceId);
    }

    ScriptTransform transform{*this};

  private:
    friend class GameObject::CallbackScope;
    friend class GameObjectRef;
    friend class ScriptModule;
    friend class ScriptTransform;
    template <typename... Args> friend class ScriptEvent;

    /// @brief 既存の要求経路から型付き Callback へ、同じ借用期間の参照を渡す
    template <ScriptAssetKind Kind>
    [[nodiscard]] static scriptAssetReady adapt_asset_ready(std::function<void(const LoadedAsset<Kind> &)> a_ready)
    {
        if (!a_ready)
        {
            return {};
        }
        return [ready = std::move(a_ready)](const ScriptLoadedAsset &a_asset) { ready(LoadedAsset<Kind>(a_asset)); };
    }

    /// @brief 発行側の時間を継承し、購読側の Entity で同期通知する
    template <typename Callback> [[nodiscard]] Result<void> invoke_event(Callback &&a_callback)
    {
        const auto *caller = m_scriptAccess ? m_scriptAccess->callback : nullptr;
        if (!caller || caller->object.handle().world != m_entity.world ||
            *m_scriptAccess->callDepth >= GameObject::k_maxCallDepth)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "ScriptEvent.callback_context"});
        }
        const GameObject object(caller->object.m_api, m_entity, m_scriptAccess);
        try
        {
            // 同じ Tick の先行処理が無効化・破棄を要求してから on_disable に入るまでの配送も止める
            if (!script::require(object.is_alive()) || !script::require(object.is_active()))
            {
                return Result<void>::success();
            }
            GameObject::CallScope depth(*m_scriptAccess->callDepth);
            GameObject::CallbackScope callback(*this, object, caller->update);
            return callback.finish(a_callback());
        }
        catch (const Error &error)
        {
            return Result<void>::failure(error);
        }
    }

    // 購読者が Callback を所有する。停止・失敗時は全て、無効化では on_enable の購読を破棄する
    struct EventSubscription
    {
        bool isConnected = true;
        bool isActivationScoped = false;
    };

    std::vector<std::shared_ptr<EventSubscription>> m_eventSubscriptions;
    detail::AsyncRequests m_asyncRequests;
    ManagedPageQueue *m_managedPages = nullptr;
    GameObject::ScriptAccess *m_scriptAccess = nullptr;
    GameObject::CallbackScope *m_callback = nullptr;
    CueScriptInstance m_instanceToken = 0;
    CueScriptEntity m_entity{};
    bool m_acceptsSubscriptions = false;
    bool m_isRegisteringForActivation = false;
    bool m_isActive = false;
};
} // namespace cue
