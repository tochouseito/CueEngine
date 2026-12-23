#pragma once

#include <optional>
#include <vector>

#include <Foundation/Result.h>
#include <RenderData/SkeletalAnimationData.h>

namespace cue
{
class AssetCatalog;
class IFileSystem;
class MeshData;
struct ModelAsset;

/// @brief 名前で対応付けた骨格へ Clip を移す。両者の Rest Pose と軸・体格補正を使い、入力は変更しない
[[nodiscard]] Result<std::vector<AnimationClipDesc>> retarget_animation(const SkinnedMeshData &a_source,
    const SkinnedMeshData &a_target, const AnimationRetarget &a_profile);

/// @brief 対象 Model に対応する手動設定を読み込む。未設定時は空を返す
[[nodiscard]] Result<std::optional<AnimationRetarget>> load_animation_retarget(IFileSystem &a_files,
    const ModelAsset &a_target);

/// @brief Editor から対象モデルと手動設定を更新する。書込み失敗時は直前の設定に戻す
[[nodiscard]] Result<void> save_animation_retarget(IFileSystem &a_files, const AssetCatalog &a_catalog,
    const ModelAsset &a_target, const AnimationRetarget &a_profile);

/// @brief GLB 再取り込みの公開前に、新しい骨格に合わせて手動設定から Clip を再生成する
[[nodiscard]] Result<void> restore_retargeted_animation(IFileSystem &a_files, const AssetCatalog &a_catalog,
    const ModelAsset &a_target, MeshData &a_mesh);
} // namespace cue
