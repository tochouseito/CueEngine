#pragma once

#include <cmath>
#include <cstdint>

#include <Math/Transform.h>

namespace cue
{
/// @brief Link の始点は Object の World 位置、終点は destination に指定した World 座標
enum class NavigationRole : std::uint8_t
{
    Surface,
    Obstacle,
    Agent,
    Link,
};

enum class NavigationSource : std::uint8_t
{
    Box,
    StaticMesh,
    Terrain,
    Collider,
};

enum class NavigationLinkKind : std::uint8_t
{
    Jump,
    Ladder,
    Door,
};

/// @brief Scene 上の元データ。実行時の経路や移動状態は保存しない
struct NavigationSettings final
{
    NavigationRole role = NavigationRole::Surface;
    math::float3 halfExtents{0.5f, 0.5f, 0.5f};
    float radius = 0.35f;
    float height = 1.8f;
    float maxStep = 0.3f;
    float maxSlope = 45.0f;
    float speed = 2.5f;
    bool moveOnStart = false;
    math::float3 destination{};
    NavigationSource source = NavigationSource::Box;
    // 0 は Scene ごとに分離する。明示的に指定された同一グループのみ Scene 境界を越えられる
    std::uint32_t connectionGroup = 0;
    NavigationLinkKind linkKind = NavigationLinkKind::Jump;
    bool bidirectional = true;
    bool isEnabled = true;

    /// @brief 保存時と NavMesh 再構築時で同じ入力条件を使う
    [[nodiscard]] bool valid() const noexcept
    {
        return role <= NavigationRole::Link && source <= NavigationSource::Collider &&
               linkKind <= NavigationLinkKind::Door && math::is_finite(halfExtents) && math::is_finite(destination) &&
               halfExtents.x > 0.0f && halfExtents.y > 0.0f && halfExtents.z > 0.0f &&
               radius >= 0.05f && radius <= 10.0f && height >= 0.15f && height <= 10.0f &&
               maxStep >= 0 && maxStep < height && maxSlope >= 0 && maxSlope < 90.0f &&
               speed > 0 && speed <= 100.0f;
    }
    /// @brief 古い操作と値が変わらなければ Undo に追加しない
    [[nodiscard]] bool operator==(const NavigationSettings &) const noexcept = default;
};

/// @brief 移動要求ごとに経路を検査する。経路が遮断された場合も Unreachable を通知する
enum class NavigationStatus : std::uint8_t
{
    Idle,
    Pending,
    Moving,
    Arrived,
    Unreachable,
};
} // namespace cue
