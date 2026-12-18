#pragma once

#include <optional>

#include <Script/AsyncRequests.h>
#include <Script/GameObject.h>
#include <Script/ScriptTransform.h>

namespace cue
{
/// @brief 世代付き Entity を現在の Script Callback で解決して操作する非所有参照
/// World の Owner Thread 専用。破棄済みの Entity は false になり、操作時は cue::Error を送出する
class GameObjectRef final
{
  public:
    /// @brief 検索の結果と失敗理由を保持する。EngineApi や Component の Pointer を保持しない
    explicit GameObjectRef(Result<GameObject> a_object);
    /// @brief Transform の窓口をこの参照に固定する
    GameObjectRef(const GameObjectRef &) = delete;
    /// @brief Transform の所属先を変えない
    GameObjectRef &operator=(const GameObjectRef &) = delete;
    /// @brief 現在の Callback の World で対象を利用できるか確認する
    [[nodiscard]] explicit operator bool() const;
    /// @brief 呼出側で失敗を処理するときだけ、現在の Callback 内で有効な Object を借用する
    [[nodiscard]] Result<GameObject> try_object() const;
    /// @brief Entity 自身の有効状態を World の正本から取得する
    [[nodiscard]] bool is_active() const;
    /// @brief Entity の有効状態を変更する。失敗時は cue::Error を送出する
    void set_active(bool a_isActive) const;
    /// @brief 対象を検索から外し、World の更新境界で破棄する
    void destroy() const;
    /// @brief 同じ Scene Instance の親へ変更し、Local Transform を維持する
    void set_parent(const GameObjectRef &a_parent) const;
    /// @brief Local Transform を保ったままルートに戻す
    void clear_parent() const;
    /// @brief 親を参照する。ルートなら空の参照を返す
    [[nodiscard]] GameObjectRef parent() const;
    /// @brief World が直近に同期した姿勢を所有値で取得する
    [[nodiscard]] math::floatTransform world_transform() const;
    /// @brief 対象を World の唯一のメインカメラとして設定する
    void set_main_camera() const;
    /// @brief オブジェクト固有の線形 RGBA を適用する
    void set_base_color(math::float4 a_color) const;
    /// @brief オブジェクト固有の色を解除し、Material の値を使う
    void clear_base_color() const;
    /// @brief 読み込み完了 Callback の Material を描画対象へ適用する
    void set_material(const ScriptLoadedAsset &a_asset) const;
    /// @brief 型付き読込結果を同じ Callback 内で描画対象へ適用する
    void set_material(const LoadedMaterial &a_asset) const;
    /// @brief Owner Thread で Material の読込と適用を予約する。失敗時は現在値を維持する
    [[nodiscard]] ScriptAssetRequest set_material_async(const MaterialRef &a_material,
                                                        scriptAsyncError a_failed = {}) const;
    /// @brief Runtime の Material 指定を外す
    void clear_material() const;
    /// @brief 読み込み完了 Callback の Texture を描画対象へ適用する
    void set_base_color_texture(const ScriptLoadedAsset &a_asset) const;
    /// @brief 型付き読込結果を同じ Callback 内で描画対象へ適用する
    void set_base_color_texture(const LoadedTexture &a_asset) const;
    /// @brief Runtime の Texture 指定を外す
    void clear_base_color_texture() const;

    ScriptTransform transform{*this};

  private:
    /// @brief World が返した非所有の世代付き Entity を参照にする
    explicit GameObjectRef(CueScriptEntity a_entity) noexcept;

    CueScriptEntity m_entity{};
    std::optional<Error> m_error;
};

/// @brief 現在の World の Camera を同じ Owner Thread の Script Callback で操作する
class CameraRef final
{
  public:
    /// @brief Camera 対象の検索結果を保存し、実体には操作時だけアクセスする
    explicit CameraRef(Result<GameObject> a_object);
    /// @brief メインカメラが未選択または失効済みなら false
    [[nodiscard]] explicit operator bool() const;
    /// @brief 垂直 FOV を度数で取得する
    [[nodiscard]] float vertical_fov_degrees() const;
    /// @brief 垂直 FOV だけを置き換える。無効な値では現在の投影を維持する
    void set_vertical_fov_degrees(float a_degrees) const;

  private:
    GameObjectRef m_object;
};
} // namespace cue
