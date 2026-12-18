#pragma once

#include <functional>
#include <optional>
#include <string>

#include <Foundation/Path.h>
#include <Foundation/Result.h>

namespace cue
{
class IFileSystem;

/// @brief 保存済み Model の永続 ID と、単一の使用 Slot に既定 Material がある場合の永続 ID
struct ImportedModel final
{
    std::string meshId;
    std::optional<std::string> materialId;
};

enum class ObjMaterialImport
{
    KeepExisting,
    FromSource
};

/// @brief Content 内の OBJ と MTL / PNG を読み、Mesh と Material Slot を持つ Model を登録する
/// 同じ Content の書込みは呼出側で直列化する。FileSystem と ID Generator は呼出中だけ借りる
/// 再 Import は MTL 名に対応する Slot と編集済み Material の割当てを維持し、FromSource で定義も更新する
/// 公開が失敗した場合は旧 Model と変更前の依存を維持し、復元に失敗した場合は Error に含める
[[nodiscard]] Result<ImportedModel> import_obj_model(IFileSystem &a_files, const Path &a_contentRoot,
                                                     const Path &a_source,
                                                     const std::function<Result<std::string>()> &a_generateId,
                                                     ObjMaterialImport a_materialImport = ObjMaterialImport::KeepExisting);
} // namespace cue
