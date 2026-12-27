#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Path.h>
#include <ScriptData/ScriptData.h>

namespace cue
{
enum class EditorAssetKind
{
    File,
    Scene,
    Script,
    Texture,
    Material,
    ModelSource,
    FbxModelSource,
    Model,
    Prefab,
    TableSource,
    DataTable,
    AudioSource,
    AudioClip,
    Effect,
    PanoramaSource,
};

enum class EditorAssetOperation
{
    CreateFolder,
    Rename,
    Move,
    Copy,
    Trash,
    Restore,
};

/// @brief 削除前の Content 相対名と復元時に再検証する Operation ID
struct EditorAssetTrashEntry final
{
    std::string id;
    std::string original;
};

/// @brief Asset の表示に必要な所有値。Script の Path は代表の cpp を指す
struct EditorAsset final
{
    Path path;
    std::string name;
    EditorAssetKind kind = EditorAssetKind::File;
    std::string scriptTypeId;
    bool isMissing = false;
};

/// @brief FileSystem の列挙結果を UI 専用のツリーにする
struct EditorAssetFolder final
{
    Path path;
    std::string name;
    std::vector<EditorAssetFolder> folders;
    std::vector<EditorAsset> assets;
};

/// @brief Inspector が選択肢に使う Material の永続 ID と表示名
struct EditorMaterialChoice final
{
    std::string assetId;
    std::string name;
};

/// @brief Script の Scene / Prefab / Asset 参照の一覧に表示する永続 ID と名前
struct EditorScriptReferenceChoice final
{
    ScriptPropertyKind kind;
    std::string id;
    std::string name;
    ScriptAssetKind assetKind = ScriptAssetKind::Any;
    Path path;

    /// @brief 同じ文字列表現の参照でも Scene・Prefab・Asset と具体的な種類を区別する
    [[nodiscard]] bool matches(ScriptPropertyKind a_kind, ScriptAssetKind a_assetKind) const noexcept
    {
        return kind == a_kind && (a_assetKind == ScriptAssetKind::Any || assetKind == a_assetKind);
    }
};

/// @brief Host が検証した削除対象と影響範囲を Frame 中だけ借用する
struct EditorScriptRemovalView final
{
    std::string_view name;
    std::span<const std::string> files;
    std::span<const std::string> uses;
    bool requiresSceneSave = false;
    bool canDelete = true;
};
} // namespace cue
