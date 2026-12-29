#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <Math/Matrix4x4.h>
#include <Math/Scalar.h>
#include <Math/Vector3.h>
#include <RenderData/AnimationPlayback.h>
#include <RenderData/EffectBlendMode.h>
#include <RenderData/EffectMotion.h>
#include <RenderData/EffectParticleSettings.h>
#include <RenderData/EffectPlayback.h>
#include <RenderData/EffectRenderMode.h>
#include <RenderData/GameUi.h>
#include <RenderData/MaterialProgram.h>
#include <RenderData/RenderLine.h>

namespace cue
{
struct TextureResource;

/// @brief 描画 Frame が所有する Camera の値。Aspect は描画先の寸法から決める
struct RenderCameraData final
{
    math::float4x4 view;
    float verticalFovRadians = math::degrees_to_radians(60.0f);
    float nearClip = 0.1f;
    float farClip = 1000.0f;
};

/// @brief Model 内で安定した Slot ID と、Object が選択した Material ID を所有する
struct RenderMaterialSlotOverride final
{
    std::string slotId;
    std::string materialAssetId;
};

/// @brief 行列、Mesh / Material ID、実行時の Base Color と CPU Texture を所有する
struct RenderObjectData final
{
    math::float4x4 world;
    std::string meshId;
    std::optional<std::string> materialId;
    std::shared_ptr<const TextureResource> textureOverride;
    std::optional<std::array<float, 4>> baseColorOverride;
    std::vector<RenderMaterialSlotOverride> materialSlotOverrides;
    // 未指定では Model 全体、指定時は Model 内の一つの Mesh を描画する
    std::optional<std::uint32_t> modelMeshIndex;
    // 未設定の旧 Scene と直接送られる描画データは、共通時刻で先頭 Clip を再生する
    std::optional<AnimationPlaybackFrame> animation;
    std::vector<MaterialParameterValue> materialParameters;
};

/// @brief Scene 全体に適用する線形 RGB と強度を所有する
struct RenderAmbientLight final
{
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 0.2f;
};

/// @brief World 空間の位置と有効半径、線形 RGB と強度を所有する
struct RenderPointLight final
{
    math::float3 position{};
    float range = 4.0f;
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    std::uint32_t castsShadow = 0;
};

/// @brief 平行光の World 空間での光線方向と、線形 RGB・強度を所有する
struct RenderDirectionalLight final
{
    math::float3 direction{0.0f, 0.0f, -1.0f};
    float intensity = 1.0f;
    math::float3 color{1.0f, 1.0f, 1.0f};
    // GPU と IPC で同じ値を受け渡せるよう 32 bit の整数を使う
    std::uint32_t castsShadow = 0;
};

static_assert(sizeof(RenderDirectionalLight) == 32 && offsetof(RenderDirectionalLight, intensity) == 12 &&
              offsetof(RenderDirectionalLight, color) == 16 && offsetof(RenderDirectionalLight, castsShadow) == 28);

/// @brief スポットライトの World 空間の位置・方向と、距離・角度の減衰に必要な値を所有する
struct RenderSpotLight final
{
    math::float3 position{};
    float range = 4.0f;
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    math::float3 direction{0.0f, 0.0f, -1.0f};
    float cosOuterAngle = 0.8660254f;
    float cosInnerAngle = 0.9659258f;
    // 平行光源と同じく、Play IPC と描画の両方で 32 bit の Flag として扱う
    std::uint32_t castsShadow = 0;
};

// 単体 Asset の上限とは区別し、抽出・Play 通信・GPU の View 単位の許容量を共有する
inline constexpr std::size_t k_maxViewEffectEmitters = 128;
inline constexpr std::uint32_t k_effectLutSize = 256;

// 点光源とスポットライトは同じクラスタ一覧に入るため、局所光源の合計に同じ上限を適用する
inline constexpr std::size_t k_maxRenderPointLights = 16'384;
inline constexpr std::size_t k_maxRenderSpotLights = k_maxRenderPointLights;
inline constexpr std::size_t k_maxRenderDirectionalLights = 16;

/// @brief 粒子群の確定値。CPU は経過時間を渡し、個々の放出時刻・位置・生存判定は GPU が求める
struct RenderEffectEmitter final
{
    math::float3 origin{};
    math::float3 direction{0.0f, 1.0f, 0.0f};
    float ageSeconds = 0.0f;
    float lifetimeSeconds = 1.0f;
    float speed = 3.0f;
    float size = 0.12f;
    std::array<float, 4> color{1.0f, 0.55f, 0.2f, 1.0f};
    std::uint32_t count = 64;
    std::uint32_t seed = 0;
    std::optional<std::string> textureAssetId;
    EffectPlayback playback;
    EffectBlendMode blendMode = EffectBlendMode::Additive;
    EffectRenderMode renderMode = EffectRenderMode::Sprite;
    EffectMotion motion;
    EffectParticleSettings particles;
    // 旧 Snapshot と手動生成用の 4 制御点。高密度テーブルがあればそちらを優先する
    std::array<std::array<float, 4>, 4> particleGradient{{{1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}}};
    std::array<float, 4> particleSizeCurve{1, 1, 1, 1};
    EffectAdvancedSettings advanced;
    // Play の境界を越えるのは ID のみ。描画時にその Frame が保持する登録世代へ解決する
    std::optional<std::string> modelAssetId;
    std::optional<std::string> materialAssetId;
    // 再生世代とノード経路で履歴を区別する。0 は単発の手動 Snapshot
    std::uint64_t instanceKey = 0;
    double elapsedSeconds = 0.0;
    bool preserveHistory = false;
    std::uint64_t eventSourceKey = 0;
    // 寿命を均等に分割した RGBA と大きさ。曲線なしでは追加メモリを持たない
    std::vector<std::array<float, 5>> lifetimeTable;
};

/// @brief 非有限の寿命倍率を補間や GPU アドレスの計算へ持ち込まない
[[nodiscard]] inline bool is_valid_effect_table(const RenderEffectEmitter &a_emitter) noexcept
{
    if (a_emitter.lifetimeTable.empty())
    {
        return true;
    }
    if (a_emitter.lifetimeTable.size() != k_effectLutSize)
    {
        return false;
    }
    for (const auto &row : a_emitter.lifetimeTable)
    {
        for (std::size_t i = 0; i < row.size(); ++i)
        {
            if (!(row[i] >= 0 && row[i] <= (i == 4 ? 100 : 1)))
            {
                return false;
            }
        }
    }
    return true;
}

/// @brief World・Play IPC・Renderer で照射範囲と影の Flag を同じ条件で検証する
[[nodiscard]] inline bool is_valid_render_point_light(const RenderPointLight &a_light) noexcept
{
    const auto &color = a_light.color;
    return math::is_finite(a_light.position) && std::isfinite(a_light.range) && a_light.range > 0.0f &&
           color.x >= 0.0f && color.x <= 1.0f && color.y >= 0.0f && color.y <= 1.0f &&
           color.z >= 0.0f && color.z <= 1.0f && std::isfinite(a_light.intensity) && a_light.intensity >= 0.0f &&
           a_light.castsShadow <= 1;
}

/// @brief World・Play IPC・Renderer の境界で同じ単位方向と光量の前提を適用する
[[nodiscard]] inline bool is_valid_render_directional_light(const RenderDirectionalLight &a_light) noexcept
{
    const auto &color = a_light.color;
    const auto directionLengthSquared = math::dot(a_light.direction, a_light.direction);
    return std::abs(directionLengthSquared - 1.0f) <= 1.0e-4f && color.x >= 0.0f && color.x <= 1.0f &&
           color.y >= 0.0f && color.y <= 1.0f && color.z >= 0.0f && color.z <= 1.0f &&
           std::isfinite(a_light.intensity) && a_light.intensity >= 0.0f && a_light.castsShadow <= 1;
}

/// @brief World・Play IPC・Renderer の境界で、描画用の単位方向と角度の開きを検証する
[[nodiscard]] inline bool is_valid_render_spot_light(const RenderSpotLight &a_light) noexcept
{
    const auto &color = a_light.color;
    const auto directionLengthSquared = math::dot(a_light.direction, a_light.direction);
    return math::is_finite(a_light.position) && std::isfinite(a_light.range) && a_light.range > 0.0f &&
           std::abs(directionLengthSquared - 1.0f) <= 1.0e-4f && color.x >= 0.0f && color.x <= 1.0f &&
           color.y >= 0.0f && color.y <= 1.0f && color.z >= 0.0f && color.z <= 1.0f &&
           std::isfinite(a_light.intensity) && a_light.intensity >= 0.0f && a_light.cosOuterAngle > 0.0f &&
           a_light.cosOuterAngle < a_light.cosInnerAngle && a_light.cosInnerAngle <= 1.0f && a_light.castsShadow <= 1;
}

/// @brief 投影箱の親子変換後の姿勢と描画に使う Material 参照
struct RenderDecalData final
{
    math::float4x4 world;
    std::string materialId;
};

/// @brief 更新側から描画側へ Move する所有値。Entity / Component / Window の Pointer は持たない
struct SceneRenderSnapshot final
{
    std::optional<RenderCameraData> camera;
    std::vector<RenderObjectData> objects;
    // Editor が要求した Frame だけ、objects と同じ順で Scene 内の永続 ID を保持する
    std::vector<std::string> objectIds;
    // Game View でのみ合成する Script の確定値
    std::vector<GameUiWidget> gameUi;
    std::vector<GameUiShape> gameUiShapes;
    // 複数の View が同じ線形色と World 空間のライトを参照する
    std::optional<RenderAmbientLight> ambientLight;
    std::vector<RenderPointLight> pointLights;
    std::vector<RenderDirectionalLight> directionalLights;
    std::vector<RenderSpotLight> spotLights;
    std::vector<RenderEffectEmitter> effectEmitters;
    // Clip 時刻を描画の速さから切り離す、更新済み Simulation の経過秒数
    double animationTimeSeconds = 0.0;
    std::vector<RenderLine> lines;
    std::vector<RenderDecalData> decals;
    // 抽出元の Host で警告に使い、描画用の IPC には送らない
    std::size_t skippedEffectEmitters = 0;
};

} // namespace cue
