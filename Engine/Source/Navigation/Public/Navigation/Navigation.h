#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <Navigation/NavigationSettings.h>

namespace cue
{
struct NavigationStateData;
using NavigationSnapshot = std::shared_ptr<const NavigationStateData>;

/// @brief GPU の寿命や Model のストリーミングから独立したローカル三角形
struct NavigationTriangles final
{
    std::vector<math::float3> positions;
    std::vector<std::uint32_t> indices;

    /// @brief 別々に取得された同じ地形を識別する
    [[nodiscard]] bool operator==(const NavigationTriangles &) const noexcept = default;
};

/// @brief X 優先の高さ格子を +Y が表になる三角形へ変換する。入力は呼出中だけ借用する
[[nodiscard]] Result<std::shared_ptr<const NavigationTriangles>>
make_navigation_terrain(std::uint32_t a_columns, std::uint32_t a_rows, float a_spacing,
                        std::span<const float> a_heights);

/// @brief 同期済み World 行列と、保存済みの床または障害物の設定
struct NavigationGeometry final
{
    NavigationSettings settings;
    math::float4x4 world;
    std::shared_ptr<const NavigationTriangles> triangles;

    /// @brief 再構築判定は設定または行列の変化に限定する
    [[nodiscard]] bool operator==(const NavigationGeometry &a_other) const noexcept
    {
        return settings == a_other.settings && world == a_other.world &&
               (triangles == a_other.triangles || (triangles && a_other.triangles && *triangles == *a_other.triangles));
    }
};

/// @brief Actor の位置・要求を受け取り、更新後の位置・状態を同じ要素へ返す
struct NavigationActor final
{
    math::float3 position{};
    math::float3 destination{};
    float speed = 0.0f;
    NavigationStatus status = NavigationStatus::Idle;
};

/// @brief 生成した NavMesh と群衆を所有する。生成・更新ともに単一 Thread で使用する
class Navigation final
{
    struct State;
    struct CreateToken final {};

  public:
    /// @brief 検証済みの探索領域だけを生成関数から引き取る
    explicit Navigation(CreateToken, std::unique_ptr<State> a_state);
    /// @brief 失敗時は部分的な Mesh を返さない。入力は呼出中だけ借用する
    [[nodiscard]] static Result<std::unique_ptr<Navigation>> build(std::span<const NavigationGeometry> a_geometry,
                                                                   const NavigationSettings &a_profile,
                                                                   std::stop_token a_stop = {});
    /// @brief 検証済みの静的レイヤーを Scene に埋め込める単一行の ASCII として返す
    [[nodiscard]] static Result<std::string> bake(std::span<const NavigationGeometry> a_geometry,
                                                  const NavigationSettings &a_profile);
    /// @brief 形状と Profile の一致を確認し、再ラスタライズせずに生成する。入力は呼出中だけ借用する
    [[nodiscard]] static Result<std::unique_ptr<Navigation>> from_bake(std::string_view a_text,
        std::span<const NavigationGeometry> a_geometry, const NavigationSettings &a_profile,
        std::stop_token a_stop = {});
    /// @brief Worker に渡す不変の地形とタイル。Owner が破棄されても参照の間は有効
    [[nodiscard]] NavigationSnapshot snapshot() const noexcept;
    /// @brief 変更範囲だけを再生成し、新しい所有値を返す。Worker で実行でき、失敗・取消で旧状態を変えない
    [[nodiscard]] static Result<std::unique_ptr<Navigation>> rebuild(NavigationSnapshot a_previous,
        std::span<const NavigationGeometry> a_geometry, std::stop_token a_stop = {});
    /// @brief 直近にラスタライズした水平タイル数。Bake 復元時は 0
    [[nodiscard]] std::size_t rebuilt_tiles() const noexcept;
    /// @brief Agent 構成だけが変わった場合に Mesh を保ち、Crowd 経路を破棄する。Owner 専用
    void reset_actors() noexcept;
    /// @brief Agent の順序と個数は再構築まで一定とする。障害物や構成が変われば再生成する
    [[nodiscard]] Result<void> update(std::span<NavigationActor> a_actors, float a_seconds);
    /// @brief Editor の平面図表示用に、各 Polygon の辺を始点と終点の順でコピーする
    [[nodiscard]] std::vector<math::float3> edges() const;
    /// @brief 到達できない経路は部分経路として返さない
    [[nodiscard]] std::vector<math::float3> route(math::float3 a_start, math::float3 a_goal) const;
    /// @brief 内部 Query と Crowd を Mesh より先に解放する
    ~Navigation();

  private:
    /// @brief 生成したタイルとリンクを独立した Detour に登録し、全て成功した場合のみ公開する
    [[nodiscard]] static Result<std::unique_ptr<Navigation>> publish(std::shared_ptr<NavigationStateData> a_data,
                                                                    std::stop_token a_stop);
    std::unique_ptr<State> m_state;
};
} // namespace cue
