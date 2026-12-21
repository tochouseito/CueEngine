#include <Platform/AsyncFile.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include <Memory/MemoryAllocator.h>
#include <Platform/FileSystem.h>
#include <Platform/Windows/WindowsFileSystem.h>

#include "../Support/TemporaryFiles.h"

namespace
{
using cue::AsyncReadCompletion;
using cue::AsyncReadStatus;
using cue::ErrorCategory;
using cue::IAsyncRead;
using cue::IFileSystem;
using cue::MemoryAllocator;
using cue::Path;
using cue::Result;

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "WindowsAsyncFileTests line %d: %s\n", __LINE__, #__VA_ARGS__);                      \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief 読み込み済みの区間だけを期待した内容と比較する
bool has_bytes(const AsyncReadCompletion &a_result, std::span<const std::byte> a_expected)
{
    return a_result.status == AsyncReadStatus::Completed && a_result.bytesRead == a_expected.size() &&
           std::ranges::equal(a_result.bytes(), a_expected);
}

/// @brief Poll が Pending の場合だけ待ち、終端結果を一度だけ受け取る
Result<AsyncReadCompletion> receive(IAsyncRead &a_request)
{
    auto polled = a_request.poll();
    if (!polled.has_value())
        return Result<AsyncReadCompletion>::failure(std::move(*polled.try_error()));
    auto &completion = *polled.try_value();
    if (completion)
        return Result<AsyncReadCompletion>::success(std::move(*completion));
    return a_request.wait();
}

/// @brief 同じ File の独立した範囲、短い読み込み、EOF、消費後の操作を検証する
int test_ranges(IFileSystem &a_files, const Path &a_path, std::span<const std::byte> a_contents)
{
    auto created = MemoryAllocator::create({256});
    auto opened = a_files.open_async(a_path);
    CHECK(created.has_value() && opened.has_value());
    auto allocator = created.take_value();
    auto file = opened.take_value();
    const auto size = file->size();
    CHECK(size.has_value() && *size.try_value() == a_contents.size());

    // 同じ Native File へ別々の位置から要求し、投入順とは異なる順で結果を受け取る
    std::unique_ptr<IAsyncRead> second;
    std::jthread caller([&]()
    {
        auto started = file->read(7, 4, *allocator);
        if (started.has_value())
            second = started.take_value();
    });
    auto firstStarted = file->read(2, 9, *allocator);
    caller.join();
    CHECK(firstStarted.has_value() && second && allocator->statistics().allocatedBytes == 13);
    auto first = firstStarted.take_value();
    {
        auto receivedSecond = receive(*second);
        auto receivedFirst = first->wait();
        CHECK(receivedSecond.has_value() && has_bytes(*receivedSecond.try_value(), a_contents.subspan(7, 4)));
        CHECK(receivedFirst.has_value() && has_bytes(*receivedFirst.try_value(), a_contents.subspan(2, 9)));
        CHECK(allocator->statistics().allocatedBytes == 13);

        // 受取済みの結果を再取得できず、所有 Buffer は結果と同時に返却される
        auto repeatedPoll = second->poll();
        CHECK(!repeatedPoll.has_value() && repeatedPoll.try_error()->category == ErrorCategory::InvalidState);
        auto repeatedWait = second->wait();
        CHECK(!repeatedWait.has_value() && repeatedWait.try_error()->category == ErrorCategory::InvalidState);
    }
    CHECK(allocator->statistics().allocatedBytes == 0);

    // 末尾をまたいだ範囲は、実際に読めた部分だけを成功として返す
    auto shortRead = file->read(a_contents.size() - 3, 10, *allocator);
    CHECK(shortRead.has_value());
    {
        auto result = receive(**shortRead.try_value());
        CHECK(result.has_value() && result.try_value()->buffer.size() == 10 &&
              has_bytes(*result.try_value(), a_contents.last(3)));
    }
    CHECK(allocator->statistics().allocatedBytes == 0);

    // 位置の上位 32 Bit を落とすと、既存の先頭範囲を読んでしまうケースも含める
    for (const auto offset : {static_cast<std::uint64_t>(a_contents.size()), (std::uint64_t{1} << 32) + 3})
    {
        auto started = file->read(offset, 5, *allocator);
        CHECK(started.has_value());
        auto result = receive(**started.try_value());
        CHECK(result.has_value() && result.try_value()->status == AsyncReadStatus::EndOfFile &&
              result.try_value()->bytesRead == 0 && result.try_value()->buffer.size() == 0);
    }
    auto zero = file->read(1, 0, *allocator);
    CHECK(zero.has_value());
    auto empty = receive(**zero.try_value());
    CHECK(empty.has_value() && has_bytes(*empty.try_value(), {}) && empty.try_value()->buffer.size() == 0);
    CHECK(allocator->statistics().allocatedBytes == 0);
    return 0;
}

/// @brief 存在しない File、不正な範囲、容量不足を正常な EOF と区別する
int test_errors(IFileSystem &a_files, const Path &a_root, const Path &a_path)
{
    auto missing = a_root.join("missing.bin");
    CHECK(missing.has_value() && !a_files.open_async(*missing.try_value()).has_value());
    CHECK(!a_files.open_async(Path{}).has_value());
    CHECK(!a_files.open_async(a_root).has_value());
    auto opened = a_files.open_async(a_path);
    auto created = MemoryAllocator::create({4});
    CHECK(opened.has_value() && created.has_value());
    auto file = opened.take_value();
    auto allocator = created.take_value();

    auto invalidStart = file->read((std::numeric_limits<std::uint64_t>::max)(), 1, *allocator);
    CHECK(!invalidStart.has_value() && invalidStart.try_error()->category == ErrorCategory::InvalidArgument);
    auto invalidEnd = file->read(static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()), 2, *allocator);
    CHECK(!invalidEnd.has_value() && invalidEnd.try_error()->category == ErrorCategory::InvalidArgument);
    if constexpr (sizeof(std::size_t) > sizeof(std::uint32_t))
    {
        auto invalidLength = file->read(0, static_cast<std::size_t>(std::uint64_t{1} << 32), *allocator);
        CHECK(!invalidLength.has_value() && invalidLength.try_error()->category == ErrorCategory::InvalidArgument);
    }
    auto full = file->read(0, 5, *allocator);
    CHECK(!full.has_value() && allocator->statistics().allocatedBytes == 0);
    auto started = file->read(0, 4, *allocator);
    CHECK(started.has_value());
    auto recovered = receive(**started.try_value());
    CHECK(recovered.has_value() && recovered.try_value()->bytesRead == 4);
    return 0;
}

/// @brief 取消は所有を維持し、別の要求を止めず、破棄時は Native I/O を回収する
int test_cancellation(IFileSystem &a_files, const Path &a_path, std::span<const std::byte> a_contents)
{
    auto opened = a_files.open_async(a_path);
    auto created = MemoryAllocator::create({a_contents.size() * 2});
    CHECK(opened.has_value() && created.has_value());
    auto file = opened.take_value();
    auto allocator = created.take_value();
    auto started = file->read(0, a_contents.size(), *allocator);
    auto independent = file->read(1, a_contents.size() - 1, *allocator);
    CHECK(started.has_value() && independent.has_value());
    auto request = started.take_value();
    auto other = independent.take_value();
    CHECK(request->cancel().has_value());

    // OS が先に完了していても、取消の呼出しでは結果 Buffer の所有権を捨てない
    CHECK(allocator->statistics().allocatedBytes == a_contents.size() * 2 - 1);
    {
        auto result = request->wait();
        CHECK(result.has_value());
        const auto &completion = *result.try_value();
        if (completion.status == AsyncReadStatus::Cancelled)
            CHECK(completion.bytesRead == 0 && completion.buffer.size() == 0);
        else
            CHECK(has_bytes(completion, a_contents));
        auto remaining = receive(*other);
        CHECK(remaining.has_value() && has_bytes(*remaining.try_value(), a_contents.subspan(1)));
    }
    CHECK(allocator->statistics().allocatedBytes == 0);

    // wait の Thread と cancel の Thread を分け、完了・取消のどちらが先でも回収する
    auto concurrent = file->read(0, a_contents.size(), *allocator);
    CHECK(concurrent.has_value());
    request = concurrent.take_value();
    bool wasCancelAccepted = false;
    std::jthread cancelling([&]() { wasCancelAccepted = request->cancel().has_value(); });
    {
        auto result = request->wait();
        cancelling.join();
        CHECK(wasCancelAccepted && result.has_value());
        const auto &completion = *result.try_value();
        CHECK((completion.status == AsyncReadStatus::Cancelled && completion.bytesRead == 0 &&
               completion.buffer.size() == 0) || has_bytes(completion, a_contents));
    }
    CHECK(allocator->statistics().allocatedBytes == 0);

    // File の外側の Owner と他の要求を放した後、結果を取らずに最後の要求を破棄する
    auto abandoned = file->read(0, a_contents.size(), *allocator);
    CHECK(abandoned.has_value());
    auto owned = abandoned.take_value();
    file.reset();
    request.reset();
    other.reset();
    allocator->shutdown();
    CHECK(allocator->statistics().allocatedBytes == a_contents.size());
    owned.reset();
    CHECK(allocator->statistics().allocatedBytes == 0);
    return 0;
}

/// @brief 確保元と File の外側の Owner を破棄しても、要求が領域と File を保持する
int test_request_ownership(IFileSystem &a_files, const Path &a_path, std::span<const std::byte> a_contents)
{
    auto opened = a_files.open_async(a_path);
    auto created = MemoryAllocator::create();
    CHECK(opened.has_value() && created.has_value());
    auto file = opened.take_value();
    auto allocator = created.take_value();
    auto started = file->read(0, a_contents.size(), *allocator);
    CHECK(started.has_value());
    auto request = started.take_value();
    file.reset();
    allocator.reset();
    auto result = receive(*request);
    CHECK(result.has_value() && has_bytes(*result.try_value(), a_contents));
    request.reset();
    CHECK(has_bytes(*result.try_value(), a_contents));
    return 0;
}
} // namespace

/// @brief 実ファイルで位置指定の非同期操作と所有・取消・終了処理を検証する
int main()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto target = fixture.root.join("日本語-非同期.bin");
    CHECK(target.has_value() && target.try_value()->is_absolute());
    const auto &path = *target.try_value();
    std::array<std::byte, 32> small{};
    for (std::size_t index = 0; index < small.size(); ++index)
        small[index] = static_cast<std::byte>(index);
    CHECK(fixture.files->write_all(path, small).has_value());
    // ドライバーを差し替えず、同期読込を明示して同じ契約を検証する
    auto fallback = cue::create_windows_file_system(cue::WindowsRangeReadMode::Synchronous);
    CHECK(fallback.has_value());
    auto synchronous = fallback.take_value();
    const auto missing = fixture.root.join("missing.bin");
    CHECK(missing.has_value() && !synchronous->open_async(*missing.try_value()).has_value());
    CHECK(!synchronous->uses_synchronous_read_fallback());
    for (auto *files : {fixture.files.get(), synchronous.get()})
    {
        CHECK(test_ranges(*files, path, small) == 0);
        CHECK(test_errors(*files, fixture.root, path) == 0);
        CHECK(test_request_ownership(*files, path, small) == 0);
    }
    CHECK(synchronous->uses_synchronous_read_fallback());

    std::vector<std::byte> large(2 * 1024 * 1024);
    for (std::size_t index = 0; index < large.size(); ++index)
        large[index] = static_cast<std::byte>((index * 17) & 255);
    CHECK(fixture.files->write_all(path, large).has_value());
    CHECK(test_cancellation(*fixture.files, path, large) == 0);
    CHECK(test_cancellation(*synchronous, path, large) == 0);
    return 0;
}
