#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Path.h>
#include <Foundation/Result.h>
#include <RenderData/EffectBlendMode.h>
#include <RenderData/EffectMotion.h>
#include <RenderData/EffectPlayback.h>
#include <RenderData/EffectRenderMode.h>

namespace cue
{
class IFileSystem;

inline constexpr std::size_t k_maxEffectAssetBytes = 32 * 1024;
inline constexpr std::size_t k_maxEffectEmittersPerAsset = 32;
inline constexpr std::size_t k_maxEffectEmitterNameBytes = 96;
inline constexpr std::uint32_t k_maxEffectParticlesPerAsset = 16'384;
inline constexpr std::uint32_t k_maxEffectParticleCount = 4096;
inline constexpr float k_maxEffectLifetime = 60.0f;
inline constexpr float k_maxEffectSpeed = 100.0f;
inline constexpr float k_maxEffectSize = 100.0f;
inline constexpr std::string_view k_defaultEffectEmitterName = "Sprite Emitter";

/// @brief 単一の Emitter の永続設定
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

    /// @brief 保存と再読込で描画設定が同じ値を保持するかを確認する
    [[nodiscard]] bool operator==(const EffectEmitterDesc &) const noexcept = default;
};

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

/// @brief 永続 ID と Effect 全体の Emitter を検証する。Texture の存在は索引側で確認する
[[nodiscard]] Result<void> validate_effect_asset(const EffectAsset &a_effect);

/// @brief Texture の直接依存を重複のない ID 昇順で返す
/// 各 ID は Effect が所有する。Effect の Emitter を変更または破棄すると無効になる
[[nodiscard]] std::vector<std::string_view> effect_texture_asset_ids(const EffectAsset &a_effect);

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
