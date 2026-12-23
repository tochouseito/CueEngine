#pragma once

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <string>
#include <utility>

#include <Windows.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include "DX12PipelineDiskCache.h"

namespace cue::dx12
{
/// @brief 実際に DXC が検索した依存先。存在しない候補も検索順の一部として記録する
struct ShaderDependency final
{
    Path path;
    std::optional<PipelineDigest> digest;
};

/// @brief Compiler の所有期間だけ保持する。呼び出しは PipelineManager のロックで直列化する
class DX12ShaderCache final
{
    static constexpr std::size_t k_maxDependencies = 512;
    static constexpr std::size_t k_maxEntry = 16 * 1024 * 1024;
    static constexpr std::size_t k_maxMemory = 32 * 1024 * 1024;
    using Bytes = std::vector<std::byte>;
    using View = std::span<const std::byte>;

    struct Stamp final
    {
        std::uint64_t size;
        std::int64_t modified;
        bool operator==(const Stamp &) const = default;
    };
    struct Observation final
    {
        Path path;
        std::optional<Stamp> stamp;
    };
    std::map<std::string, Observation, std::less<>> m_watched;
    std::map<PipelineDigest, Bytes> m_entries;
    std::size_t m_size = 0;

    /// @brief 保存済みの長さを検査してから読み位置を進める
    static bool read_size(View &a_input, std::uint32_t &a_size)
    {
        if (a_input.size() < sizeof(a_size))
        {
            return false;
        }
        std::memcpy(&a_size, a_input.data(), sizeof(a_size));
        a_input = a_input.subspan(sizeof(a_size));
        return true;
    }

    /// @brief 変更通知のためにサイズと更新時刻だけを問い合わせる
    [[nodiscard]] static std::optional<Stamp> stamp(IFileSystem &a_files, const Path &a_path)
    {
        auto info = a_files.stat(a_path);
        if (info.has_value() && *info.try_value())
        {
            const auto &file = **info.try_value();
            return Stamp{file.size, file.modifiedNanoseconds};
        }
        return {};
    }

    /// @brief 参照中の DXIL は Utils に複製済みなので、退避済みのバイト列を破棄できる
    void remember(const PipelineDigest &a_key, Bytes a_bytes)
    {
        if (const auto old = m_entries.find(a_key); old != m_entries.end())
        {
            m_size -= old->second.size();
            m_entries.erase(old);
        }
        while (!m_entries.empty() && (m_size + a_bytes.size() > k_maxMemory || m_entries.size() >= 256))
        {
            m_size -= m_entries.begin()->second.size();
            m_entries.erase(m_entries.begin());
        }
        const auto length = a_bytes.size();
        m_entries.emplace(a_key, std::move(a_bytes));
        m_size += length;
    }

    /// @brief 第2段のキーとして実際の Include 全件を検証する。時刻だけで Hit にしない
    [[nodiscard]] Microsoft::WRL::ComPtr<IDxcBlob> restore(View a_bytes, IFileSystem &a_files, IDxcUtils &a_utils)
    {
        std::uint32_t count = 0;
        if (!read_size(a_bytes, count) || count > k_maxDependencies)
        {
            return {};
        }
        for (std::uint32_t index = 0; index < count; ++index)
        {
            std::uint32_t length = 0;
            if (!read_size(a_bytes, length) || !length || length > a_bytes.size() || a_bytes.size() - length < 1)
            {
                return {};
            }
            auto path = Path::create(std::string_view(reinterpret_cast<const char *>(a_bytes.data()), length));
            a_bytes = a_bytes.subspan(length);
            const auto present = a_bytes.front();
            a_bytes = a_bytes.subspan(1);
            if (!path.has_value() || !path.try_value()->is_absolute())
            {
                return {};
            }
            watch(a_files, *path.try_value());
            if (present == std::byte{0})
            {
                auto info = a_files.stat(*path.try_value());
                if (!info.has_value() || *info.try_value())
                {
                    return {};
                }
                continue;
            }
            auto content = a_files.read_all(*path.try_value());
            const auto digest = content.has_value() ? sha256(*content.try_value()) : std::nullopt;
            if (present != std::byte{1} || !digest || a_bytes.size() < digest->size() ||
                !std::equal(digest->begin(), digest->end(), a_bytes.begin()))
            {
                return {};
            }
            a_bytes = a_bytes.subspan(digest->size());
        }
        Microsoft::WRL::ComPtr<IDxcBlobEncoding> blob;
        if (a_bytes.size() < 4 || std::memcmp(a_bytes.data(), "DXBC", 4) != 0 ||
            FAILED(a_utils.CreateBlob(a_bytes.data(), static_cast<UINT32>(a_bytes.size()), DXC_CP_ACP, &blob)))
        {
            return {};
        }
        return blob;
    }

  public:
    std::optional<std::uint64_t> version;
    std::shared_ptr<DX12PipelineDiskCache> disk;
    std::uint64_t memoryHits = 0;
    std::uint64_t fileHits = 0;
    std::uint64_t compilations = 0;
    std::uint64_t compileNanoseconds = 0;

    /// @brief 引数境界、検索順、構成、DXC とソース本体を第1段のキーにする
    [[nodiscard]] std::optional<PipelineDigest> key(const std::vector<std::wstring> &a_arguments, View a_source) const
    {
        if (!version)
        {
            return {};
        }
        std::string input("CUESHD01");
        input.append(reinterpret_cast<const char *>(&*version), sizeof(*version));
        for (const auto &argument : a_arguments)
        {
            input.append(reinterpret_cast<const char *>(argument.c_str()), (argument.size() + 1) * sizeof(wchar_t));
        }
        const auto source = sha256(a_source);
        if (!source)
        {
            return {};
        }
        input.append(reinterpret_cast<const char *>(source->data()), source->size());
        return sha256(std::as_bytes(std::span(input)));
    }

    /// @brief エラーになった参照先も監視し、新しいファイルが作成されたら再試行する
    void watch(IFileSystem &a_files, const Path &a_path)
    {
        m_watched.insert_or_assign(a_path.utf8(), Observation{a_path, stamp(a_files, a_path)});
    }

    /// @brief 失敗後は次の更新まで再試行しない。同時に変更された全ファイルを一度に消費する
    [[nodiscard]] bool changed(IFileSystem &a_files)
    {
        bool result = false;
        for (auto &[name, file] : m_watched)
        {
            const auto current = stamp(a_files, file.path);
            if (current != file.stamp)
            {
                file.stamp = current;
                result = true;
            }
        }
        return result;
    }

    /// @brief 検証中の Compiler が発見した依存先を取り込む
    void merge_watch(DX12ShaderCache &a_candidate, bool a_success)
    {
        if (a_success)
        {
            m_watched.clear();
        }
        m_watched.merge(a_candidate.m_watched);
    }

    /// @brief メモリと永続キャッシュのどちらでも同じ依存検査を行う
    [[nodiscard]] Microsoft::WRL::ComPtr<IDxcBlob> find(const PipelineDigest &a_key, IFileSystem &a_files,
                                                        IDxcUtils &a_utils)
    {
        if (const auto entry = m_entries.find(a_key); entry != m_entries.end())
        {
            auto blob = restore(entry->second, a_files, a_utils);
            if (blob)
            {
                ++memoryHits;
            }
            return blob;
        }
        if (disk)
        {
            auto bytes = disk->read_payload(a_key);
            auto blob = restore(bytes, a_files, a_utils);
            if (blob)
            {
                ++fileHits;
                remember(a_key, std::move(bytes));
                return blob;
            }
        }
        return {};
    }

    /// @brief 正常終了したコンパイルのみを保存する。書き込み失敗でも実際の Blob は返せる
    void save(const PipelineDigest &a_key, const std::vector<ShaderDependency> &a_dependencies, IDxcBlob &a_blob)
    {
        if (a_dependencies.size() > k_maxDependencies || a_blob.GetBufferSize() > k_maxEntry)
        {
            return;
        }
        Bytes bytes;
        auto append = [&](View a_bytes) { bytes.insert(bytes.end(), a_bytes.begin(), a_bytes.end()); };
        auto size = [&](std::uint32_t a_size) { append(std::as_bytes(std::span(&a_size, 1))); };
        size(static_cast<std::uint32_t>(a_dependencies.size()));
        for (const auto &dependency : a_dependencies)
        {
            const auto &path = dependency.path.utf8();
            if (bytes.size() + path.size() + 37 > k_maxEntry)
            {
                return;
            }
            size(static_cast<std::uint32_t>(path.size()));
            append(std::as_bytes(std::span(path)));
            bytes.push_back(dependency.digest ? std::byte{1} : std::byte{0});
            if (dependency.digest)
            {
                append(*dependency.digest);
            }
        }
        if (bytes.size() + a_blob.GetBufferSize() > k_maxEntry)
        {
            return;
        }
        append({static_cast<const std::byte *>(a_blob.GetBufferPointer()), a_blob.GetBufferSize()});
        if (disk)
        {
            disk->write_payload(a_key, bytes);
        }
        remember(a_key, std::move(bytes));
    }
};
} // namespace cue::dx12
