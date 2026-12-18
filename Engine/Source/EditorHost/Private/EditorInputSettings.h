#pragma once

#include <string>

#include <EditorUi/EditorLanguage.h>
#include <Project/InputSettings.h>

namespace cue
{
class IFileSystem;
class Project;

/// @brief Project の入力設定の編集値を保持し、明示保存時だけ公開する
/// Editor の Owner Thread 専用。FileSystem と Project は draw の間だけ借用する
class EditorInputSettings final
{
  public:
    /// @brief Project の切替や終了時に保存確認が必要か返す
    [[nodiscard]] bool is_dirty() const noexcept { return m_isDirty; }

    /// @brief 下書きを検証して Project の設定へ保存する。失敗時は下書きを保持する
    [[nodiscard]] Result<void> save(IFileSystem &a_files, const Project &a_project);

    /// @brief 入力割当を編集し、失敗の診断を Tab 内に保持する
    void draw(IFileSystem &a_files, const Project &a_project, EditorLanguage a_language, bool a_canEdit);

  private:
    inputSettings m_draft;
    std::string m_error;
    bool m_hasLoaded = false;
    bool m_canEditDraft = false;
    bool m_isDirty = false;
    bool m_wasSaved = false;
};
} // namespace cue
