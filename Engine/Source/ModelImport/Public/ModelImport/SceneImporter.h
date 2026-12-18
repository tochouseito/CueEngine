#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <Foundation/Path.h>
#include <Foundation/Result.h>
#include <Math/Transform.h>

namespace cue
{
class IFileSystem;

/// @brief 場所を共有する静的 Model の表示名と永続 ID
struct ImportedScenePart final
{
    std::string name;
    std::string meshId;
};

/// @brief 共有 Model 内の一つの Mesh を指す永続 Asset ID と Mesh の番号
struct ImportedSceneNodeMesh final
{
    std::string meshId;
    std::uint32_t modelMeshIndex = 0;
};

/// @brief 親から見た姿勢と、同じ座標系にある Model Mesh の範囲を保持する
struct ImportedSceneNode final
{
    std::string name;
    std::optional<std::size_t> parentIndex;
    math::floatTransform localTransform;
    std::vector<ImportedSceneNodeMesh> meshes;
    std::string sourceId;
};

struct ImportedModelScene final
{
    std::string name;
    std::vector<ImportedScenePart> parts;
    // 親の番号は自分より前を指す。FBX の Node 保持時だけ設定する
    std::vector<ImportedSceneNode> nodes;
};

/// @brief 元 File、変換時の推定 Geometry、各 Part の資産上限
struct ModelSceneImportBudget final
{
    std::size_t maxSourceBytes = 512ull * 1024 * 1024;
    std::size_t maxDecodedBytes = 1024ull * 1024 * 1024;
    std::size_t maxPartVertices = 1'000'000;
    std::size_t maxPartIndices = 3'000'000;
    std::size_t maxParts = 1024;
};

enum class FbxAnimationImport
{
    Reject,
    Ignore
};

/// @brief Content 内の OBJ、FBX、GLB の配置を共通座標の Model 群として登録する
/// Skinned GLB は骨格を維持した一つの Part として配置する
/// 呼出側で同じ Content の書込みを直列化する。FileSystem と ID Generator は呼出中だけ借りる
/// 再 Import は既存 Part の ID と Material の編集を引き継ぐ。失敗した場合は今回の変更を戻す
/// FBX の Animation を除外する場合はファイルに保存された静的な Node Transform を使う
/// FBX の Node を保持する場合は Mesh の頂点を局所座標で保存し、配置を nodes に返す
/// 再 Import は元の階層で識別した Node に既存 Part と Mesh 番号を割り当て直す
/// Node の照合や既存配置の維持ができない場合、変更前の Model を保持して失敗する
[[nodiscard]] Result<ImportedModelScene> import_model_scene(
    IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
    const std::function<Result<std::string>()> &a_generateId, const ModelSceneImportBudget &a_budget = {},
    FbxAnimationImport a_animation = FbxAnimationImport::Reject, bool a_preserveNodes = false);
} // namespace cue
