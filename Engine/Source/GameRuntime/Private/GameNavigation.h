#pragma once

#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <tuple>
#include <vector>

#include <Jobs/JobSystem.h>
#include <Navigation/Navigation.h>
#include <Runtime/WorldHandle.h>
#include <Runtime/WorldSystem.h>

namespace cue
{
class SceneStreaming;
struct ModelResource;

/// @brief World の更新順に従い、Script から要求された移動を Jolt へ姿勢を渡す前に反映する
class GameNavigation final : public WorldSystem
{
  public:
    /// @brief Scene と JobSystem は Owner だけが借用し、非同期処理には地形の所有値だけを渡す
    GameNavigation(JobSystem *a_jobs, const SceneStreaming *a_scenes, SceneInstanceHandle a_startup,
                   const std::string &a_bake);
    /// @brief 経路制御は移動 Animation と物理判定に先行する
    [[nodiscard]] WorldSystemDesc describe() const override;
    /// @brief Scene 実体ごとに歩行面を共有し、アンロード済みの経路を更新後に解放する
    [[nodiscard]] Result<void> update(World &a_world, const WorldUpdateContext &a_context) override;
    /// @brief 回収中の Worker に取消を通知する。停止時には Worker の完了を待たない
    [[nodiscard]] Result<void> shutdown(World &) override;

  private:
    struct Input final
    {
        std::vector<SceneInstanceHandle> scenes;
        std::vector<NavigationGeometry> geometry;
        bool complete = true;

        [[nodiscard]] bool operator==(const Input &) const = default;
    };
    struct Build final
    {
        std::uint64_t revision;
        std::shared_ptr<const Input> input;
        NavigationSnapshot previous;
        NavigationSettings profile;
        std::shared_ptr<const std::string> bake;
        std::unique_ptr<Navigation> output;

        /// @brief Editor の Bake を検証し、再利用できないときだけ地形を再生成する
        [[nodiscard]] Result<void> run(std::stop_token a_stop);
    };
    struct Pending final
    {
        JobHandle job;
        std::stop_source stop;
        std::shared_ptr<Build> build;

        /// @brief Agent がいなくなった場合も実行済みの結果を公開せず、実行中なら停止を要求する
        ~Pending() { stop.request_stop(); }
    };
    struct Group final
    {
        std::vector<EntityHandle> ids;
        std::vector<EntityHandle> previousIds;
        std::vector<NavigationActor> actors;
        NavigationSettings profile;
        std::unique_ptr<Navigation> mesh;
        std::unique_ptr<Pending> pending;
        std::uint64_t applied = 0;
    };
    struct Island final
    {
        Input collected;
        std::shared_ptr<const Input> current;
        std::uint64_t revision = 0;
        // 半径、身長、段差、傾斜の組み合わせごとに別の Mesh と Crowd を保持する
        std::map<std::tuple<float, float, float, float>, Group> groups;
    };
    struct CachedShape final
    {
        std::shared_ptr<const ModelResource> model;
        std::shared_ptr<const NavigationTriangles> triangles;
        bool used = false;
    };

    /// @brief Active な地形と Agent を、明示された接続グループまたは Scene 世代で分類する
    [[nodiscard]] Result<void> collect(World &a_world);
    /// @brief Collider と Model を Editor と同じ三角形へ変換し、親子移動時は行列だけを更新する
    [[nodiscard]] bool resolve_shape(World &a_world, EntityHandle a_id, NavigationGeometry &a_geometry);
    /// @brief 完了済みで入力世代が一致した Job だけを公開する。変更中は古い経路を使わない
    [[nodiscard]] Result<void> advance(Island &a_island, Group &a_group);

    JobSystem *m_jobs;
    const SceneStreaming *m_scenes;
    SceneInstanceHandle m_startup;
    std::shared_ptr<const std::string> m_startupBake;
    // 接続グループが 0 の場合だけ Scene の Slot と世代で分離する
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint64_t>, Island> m_islands;
    // Model ID と区画、または Sphere / Capsule の寸法を共有キーとする
    std::map<std::tuple<std::string, std::optional<std::uint32_t>, float, float>, CachedShape> m_shapes;
};
} // namespace cue
