#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include <Foundation/Result.h>
#include <Memory/MemoryAllocator.h>

namespace cue
{
/// @brief I/O が正常に完了したか、開始位置が EOF だったか、取消が成立したかを区別する
enum class AsyncReadStatus
{
    Completed,
    EndOfFile,
    Cancelled,
};

/// @brief 1 件の完了結果を所有し、正常時は実際に読み込んだ範囲を借用できる
struct AsyncReadCompletion final
{
    AsyncReadStatus status = AsyncReadStatus::Completed;
    std::size_t bytesRead = 0;
    // 正常時のバッファには要求した容量がある。部分読込では末尾の未初期化領域を読まない
    MemoryBuffer buffer;

    /// @brief バッファの返却、再確保または破棄まで実際の読込み済みバイトを借用する
    [[nodiscard]] std::span<const std::byte> bytes() const & noexcept
    {
        return buffer.bytes().first((std::min)(bytesRead, buffer.size()));
    }

    std::span<const std::byte> bytes() const && = delete;
};

/// @brief 一つの非同期読込を所有し、OS 側の完了までバッファの寿命を維持する
/// poll と wait は外部で直列化する。cancel はこれらと並行して呼べる。破棄は全呼出しの終了後に行う
/// 完了した結果は一度だけ受け取れる。EOF、取消、失敗では読込みバッファを解放する
/// File の共有所有は結果取得と並行した cancel に備え、要求の破棄まで保持する
class IAsyncRead
{
  public:
    /// @brief 残った処理に取消を要求し、I/O の終了を待ってから所有物を解放する
    virtual ~IAsyncRead() = default;
    IAsyncRead(const IAsyncRead &) = delete;
    IAsyncRead &operator=(const IAsyncRead &) = delete;

    /// @brief 待たずに状態を確認する。未完了なら空、完了なら一度だけ結果を返す
    [[nodiscard]] virtual Result<std::optional<AsyncReadCompletion>> poll() = 0;
    /// @brief I/O が完了するまで呼出 Thread を待機させ、一度だけ結果を返す
    [[nodiscard]] virtual Result<AsyncReadCompletion> wait() = 0;
    /// @brief この要求の取消を通知する。最終的な成否とバッファの扱いは poll または wait が確定する
    /// I/O が先に完了した場合も取消要求自体は成功する。再度呼び出せる
    [[nodiscard]] virtual Result<void> cancel() = 0;

  protected:
    /// @brief Platform 実装の一意所有要求を構築する
    IAsyncRead() = default;
};

/// @brief ファイル位置を固定した読込を複数投入できる読取り専用の File Handle
/// size と read は同時に呼べる。投入済みの要求は File Handle の破棄後も完了まで利用できる
/// File Handle の破棄は size と read の呼出しと直列化する
class IAsyncFile
{
  public:
    /// @brief ファイルの所有を返却する。投入済み要求は各 Owner が回収する
    virtual ~IAsyncFile() = default;
    IAsyncFile(const IAsyncFile &) = delete;
    IAsyncFile &operator=(const IAsyncFile &) = delete;

    /// @brief 開いている File 自体のバイト数を取得する。Cursor を変えない
    [[nodiscard]] virtual Result<std::uint64_t> size() const = 0;

    /// @brief 絶対バイト位置から指定長を読み込む要求を開始し、成功時に一意所有権を返す
    /// Allocator は開始中だけ借用し、要求へ移した Buffer が存続に必要な状態を保持する
    /// 部分読込は取得バイト数で示す。サイズ 0 は空の正常完了とする
    /// OS によっては投入時に完了または一時待機する。要求の待機・破棄を行う Thread は用途に応じて選ぶ
    [[nodiscard]] virtual Result<std::unique_ptr<IAsyncRead>> read(std::uint64_t a_offset, std::size_t a_length,
                                                                  const MemoryAllocator &a_allocator) = 0;

  protected:
    /// @brief Platform 実装の独立した読込元を構築する
    IAsyncFile() = default;
};
} // namespace cue
