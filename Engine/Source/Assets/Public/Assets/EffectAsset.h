#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <Assets/AssetId.h>
#include <Assets/EffectModule.h>
#include <Foundation/Path.h>
#include <Foundation/Result.h>
#include <RenderData/EffectBlendMode.h>
#include <RenderData/EffectMotion.h>
#include <RenderData/EffectParticleSettings.h>
#include <RenderData/EffectPlayback.h>
#include <RenderData/EffectRenderMode.h>

namespace cue
{
class IFileSystem;

inline constexpr std::size_t k_maxEffectAssetBytes = 256 * 1024;
inline constexpr std::size_t k_maxEffectEmittersPerAsset = 32;
// 参照の展開は定義数と異なる。自己参照のない分岐でも指数的に増えないよう制限する
inline constexpr std::size_t k_maxEffectNesting = 8;
inline constexpr std::size_t k_maxNestedEffectInstances = 128;
inline constexpr std::size_t k_maxEffectEmitterNameBytes = 96;
inline constexpr std::uint32_t k_maxEffectParticlesPerAsset = 262'144;
inline constexpr std::uint32_t k_maxEffectParticleCount = 65'536;
inline constexpr float k_maxEffectLifetime = 60.0f;
inline constexpr float k_maxEffectSpeed = 100.0f;
inline constexpr float k_maxEffectSize = 100.0f;
inline constexpr std::string_view k_defaultEffectEmitterName = "Sprite Emitter";

enum class EffectNodeKind : std::uint32_t
{
    Group, Emitter, PointLight, SpotLight, Audio, Effect
};

/// @brief Asset 内の永続 ID で親を参照する。0 は暗黙の Root と旧形式の未採番ノード
struct EffectNodeSettings final
{
    std::uint32_t id = 0;
    std::uint32_t parentId = 0;
    EffectNodeKind kind = EffectNodeKind::Emitter;
    bool isEnabled = true;
    bool inheritPosition = true;
    bool inheritRotation = true;
    bool inheritScale = true;
    bool castsShadow = false;
    std::array<float, 3> position{};
    std::array<float, 3> rotation{};
    std::array<float, 3> scale{1, 1, 1};
    float intensity = 1.0f;
    float range = 4.0f;
    float coneAngle = 45.0f;
    std::string assetId;

    /// @brief 編集履歴と保存済み状態を比較する
    bool operator==(const EffectNodeSettings &) const = default;
};

/// @brief 階層内の一要素。旧形式は全て Root 直下の Emitter として扱う
struct EffectEmitterDesc final
{
    // 同時放出では発生数、連続放出や Loop では同時に描画できる粒子数の上限
    std::uint32_t count = 64;
    float lifetime = 1.0f;
    float speed = 3.0f;
    float size = 0.12f;
    std::array<float, 4> color{1.0f, 0.62f, 0.24f, 0.82f};
    std::optional<std::string> textureAssetId;
    EffectPlayback playback;
    std::string name{k_defaultEffectEmitterName};
    EffectBlendMode blendMode = EffectBlendMode::Additive;
    EffectRenderMode renderMode = EffectRenderMode::Sprite;
    EffectMotion motion;
    EffectNodeSettings node;
    EffectParticleSettings particles;
    std::vector<EffectModule> modules;
    std::optional<std::string> modelAssetId;
    std::optional<std::string> materialAssetId;
    EffectAdvancedSettings advanced;

    /// @brief 保存と再読込で描画設定が同じ値を保持するかを確認する
    [[nodiscard]] bool operator==(const EffectEmitterDesc &) const noexcept = default;
};

/// @brief 永続 ID を優先し、未採番の旧ノードには並び順で空き ID を割り当てる。範囲外は 0
[[nodiscard]] std::uint32_t effect_node_id(std::span<const EffectEmitterDesc> a_emitters, std::size_t a_index) noexcept;

/// @brief 親と子の定義を同じ世代から借りる。再帰的な評価が完了するまで両方の範囲を保持する
using effectEmitterResolver = std::function<Result<std::span<const EffectEmitterDesc>>(std::string_view)>;

/// @brief 有効なモジュールで出力につながった名前付き入力を、子 Effect まで含めて列挙する
/// 同名の入力ごとに既定値が異なるため重複は残す。定義と Callback は呼出中に限り借用する
[[nodiscard]] Result<void> visit_effect_inputs(std::span<const EffectEmitterDesc> a_nodes,
                                              const effectEmitterResolver &a_resolve,
                                              const std::function<void(const EffectModule &)> &a_visit);

/// @brief 発生元が消滅した後も最後の子が再生を終えるまで必要なノードを保持する。非連携は 0
[[nodiscard]] std::array<float, k_maxEffectEmittersPerAsset>
effect_event_windows(std::span<const EffectEmitterDesc> a_nodes) noexcept;

/// @brief 全体カーブとプレビューが共有する秒単位の終端。Loop は最初の周期を表示する
struct EffectTimeline final
{
    float end = 0.0f;
    bool hasLoop = false;
    // イベント元と子を両方残す絶対時刻。Loop が続く場合は無限大
    std::array<float, k_maxEffectEmittersPerAsset> eventWindows{};
};

/// @brief 親階層の開始遅延だけを合算する。自身の開始遅延は含めない
[[nodiscard]] float effect_parent_delay(std::span<const EffectEmitterDesc> a_nodes,
                                        const EffectEmitterDesc &a_node) noexcept;

/// @brief 親の開始を基準にした終端。放出時間を持たない Light や子 Effect の周期は寿命で決まる
[[nodiscard]] constexpr float effect_track_end(const EffectEmitterDesc &a_node) noexcept
{
    return a_node.node.kind == EffectNodeKind::Emitter ? effect_playback_end(a_node.playback, a_node.lifetime)
                                                       : a_node.playback.startDelay + a_node.lifetime;
}

/// @brief Group 自身の寿命を除き、子イベントの残存時間を含めて全体の再生範囲を求める
[[nodiscard]] EffectTimeline effect_timeline(std::span<const EffectEmitterDesc> a_nodes) noexcept;

/// @brief 自分と親の開始遅延を引いた時刻を返す。無効・開始前・不正な階層は再生対象外とする
/// 呼出中だけ定義を借用し、ループ境界は音声・参照先などの利用側で決める
[[nodiscard]] std::optional<double> effect_local_time(std::span<const EffectEmitterDesc> a_nodes,
                                                      std::size_t a_index, double a_age) noexcept;

/// @brief .cuefx の永続 ID と Emitter を所有する。Pack から読んだ場合の Source は空とする
struct EffectAsset final
{
    std::string assetId;
    Path source;
    std::vector<EffectEmitterDesc> emitters{EffectEmitterDesc{}};
};

/// @brief 保存・プレビュー・製品で共通に使える Emitter の値に限定する
[[nodiscard]] Result<void> validate_effect_emitter(const EffectEmitterDesc &a_emitter);

/// @brief Emitter ごとの値と、Effect 全体の GPU Slot 使用量を検証する
[[nodiscard]] Result<void> validate_effect_emitters(std::span<const EffectEmitterDesc> a_emitters);

/// @brief 永続 ID と Effect 全体の Emitter を検証する。参照先の存在と種別は索引側で確認する
[[nodiscard]] Result<void> validate_effect_asset(const EffectAsset &a_effect);

/// @brief Texture の直接依存を重複のない ID 昇順で返す
/// 各 ID は Effect が所有する。Effect の Emitter を変更または破棄すると無効になる
[[nodiscard]] std::vector<std::string_view> effect_texture_asset_ids(const EffectAsset &a_effect);

/// @brief Audio または子 Effect の直接参照を ID 昇順に重複を除いて借用する
/// 所有者の Effect を変更または破棄するまで有効
[[nodiscard]] std::vector<std::string_view> effect_reference_asset_ids(const EffectAsset &a_effect, EffectNodeKind a_kind);

/// @brief 同じ種類の直接依存を ID 昇順に重複を除いて借用する。Effect の変更・破棄まで有効
[[nodiscard]] std::vector<std::string_view> effect_reference_asset_ids(const EffectAsset &a_effect, AssetKind a_kind);

/// @brief UTF-8 の Effect を検証して所有する。合成方式を持たない旧形式には Additive を補う
[[nodiscard]] Result<EffectAsset> parse_effect_asset(std::string_view a_text, Path a_source = {});

/// @brief 検証済み Effect を合成方式とテクスチャ ID を保持した UTF-8 に変換する
[[nodiscard]] std::string serialize_effect_asset(const EffectAsset &a_effect);

/// @brief Content 内に既定 Emitter を作る。絶対 Path と未使用 ID を指定し、既存 File を置換しない
/// FileSystem は呼出中だけ借用する。同じ Content の書込みは呼出側で直列化する
[[nodiscard]] Result<EffectAsset> create_effect_asset(IFileSystem &a_files, const Path &a_contentRoot,
                                                     const Path &a_file, std::string_view a_assetId);

/// @brief ID と File が一致する登録済み Effect を原子的に保存する。失敗時は旧定義を維持する
/// FileSystem は呼出中だけ借用する。同じ Content の書込みは呼出側で直列化する
[[nodiscard]] Result<void> save_effect_asset(IFileSystem &a_files, const Path &a_contentRoot,
                                             const EffectAsset &a_effect);
} // namespace cue
