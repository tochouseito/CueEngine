#pragma once

#include <ModelImport/ObjImporter.h>

namespace cue
{
/// @brief Content 内の GLB から Model と Material の依存 Asset を登録する
/// Skinned Mesh は 1 Skin の関節階層、逆バインド行列、LINEAR / STEP / CUBICSPLINE Clip を頂点の影響と共に保存する
/// 埋め込み PNG を使う Material は UV0 を必要とする。再 Import は既存の Slot と編集済み Material を保持する
/// Content への書込みは呼出側で直列化し、失敗時は公開済みの旧 Model と依存を維持する
[[nodiscard]] Result<ImportedModel> import_glb_model(IFileSystem &a_files, const Path &a_contentRoot,
                                                     const Path &a_source,
                                                     const std::function<Result<std::string>()> &a_generateId,
                                                     ObjMaterialImport a_materialImport = ObjMaterialImport::KeepExisting);
} // namespace cue
