#pragma once

#include <ModelImport/ObjImporter.h>

namespace cue
{
/// @brief Content 内の静的 GLB から Model と不透明 Base Color の依存 Asset を登録する
/// 埋め込み PNG を使う Material は UV0 を必要とする。再 Import は既存の Slot と編集済み Material を保持する
/// Content への書込みは呼出側で直列化し、失敗時は公開済みの旧 Model と依存を維持する
[[nodiscard]] Result<ImportedModel> import_glb_model(IFileSystem &a_files, const Path &a_contentRoot,
                                                     const Path &a_source,
                                                     const std::function<Result<std::string>()> &a_generateId,
                                                     ObjMaterialImport a_materialImport = ObjMaterialImport::KeepExisting);
} // namespace cue
