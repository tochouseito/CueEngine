#include "DX12PipelineDiskCache.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <new>
#include <string>
#include <utility>

#include <Windows.h>
#include <bcrypt.h>
#include <d3dcommon.h>
#include <winver.h>
#include <wrl/client.h>

#include <DX12/DX12RenderDevice.h>
#include <Platform/Windows/WindowsFileSystem.h>

namespace cue::dx12
{
namespace
{
constexpr std::string_view k_magic = "CUEPSO01";
constexpr std::string_view k_extension = ".pso";
constexpr std::size_t k_headerSize = k_magic.size() + PipelineDigest{}.size() * 2;
constexpr std::size_t k_maxBlobSize = 16 * 1024 * 1024;
constexpr std::size_t k_maxCacheSize = 64 * 1024 * 1024;
constexpr std::size_t k_maxEntries = 256;

/// @brief 実行中にロードされた DLL の固定 File Version を取得する
std::optional<std::uint64_t> file_version(HMODULE a_module)
{
    std::wstring path(32768, L'\0');
    const auto count = GetModuleFileNameW(a_module, path.data(), static_cast<DWORD>(path.size()));
    if (count == 0 || count >= path.size())
    {
        return std::nullopt;
    }

    DWORD unused = 0;
    const auto size = GetFileVersionInfoSizeW(path.c_str(), &unused);
    if (size == 0 || size > k_maxBlobSize)
    {
        return std::nullopt;
    }
    std::vector<std::byte> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data()))
    {
        return std::nullopt;
    }

    void* fixed = nullptr;
    UINT fixedSize = 0;
    if (!VerQueryValueW(data.data(), L"\\", &fixed, &fixedSize) || !fixed || fixedSize < sizeof(VS_FIXEDFILEINFO))
    {
        return std::nullopt;
    }

    const auto& version = *static_cast<const VS_FIXEDFILEINFO*>(fixed);
    if (version.dwSignature != VS_FFI_SIGNATURE)
    {
        return std::nullopt;
    }
    return (static_cast<std::uint64_t>(version.dwFileVersionMS) << 32) | version.dwFileVersionLS;
}

/// @brief Driver や D3D12 Runtime が変わった Blob を選択しないよう実際の Device から識別子を得る
std::optional<PipelineDigest> device_identity(const DX12RenderDevice& a_device)
{
    DXGI_ADAPTER_DESC1 adapter{};
    if (FAILED(a_device.adapter()->GetDesc1(&adapter)))
    {
        return std::nullopt;
    }

    // Hardware では DXGI が返す UMD Package 版を、WARP ではロード済み Software Driver の File Version を使う
    LARGE_INTEGER driverVersion{};
    std::optional<std::uint64_t> driver;
    if (a_device.is_warp())
    {
        if (const auto warp = GetModuleHandleW(L"d3d10warp.dll"))
        {
            driver = file_version(warp);
        }
    }
    if (!driver && SUCCEEDED(a_device.adapter()->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driverVersion)))
    {
        driver = static_cast<std::uint64_t>(driverVersion.QuadPart);
    }

    const auto runtime = GetModuleHandleW(L"d3d12.dll");
    const auto runtimeVersion = runtime ? file_version(runtime) : std::nullopt;
    const auto core = GetModuleHandleW(L"D3D12Core.dll");
    const auto coreVersion = core ? file_version(core) : std::optional<std::uint64_t>{0};
    if (!driver || !runtimeVersion || !coreVersion)
    {
        return std::nullopt;
    }

    // Adapter LUID は OS の再起動で変わり得るため永続 Key に含めない
    // 同一 PCI ID の別個体を Driver が拒否した場合は Cache なしで再試行する
#if defined(CUE_SHIPPING)
    constexpr std::uint64_t k_buildMode = 2;
#elif defined(_DEBUG)
    constexpr std::uint64_t k_buildMode = 0;
#else
    constexpr std::uint64_t k_buildMode = 1;
#endif
    const std::array<std::uint64_t, 12> values{
        adapter.VendorId,
        adapter.DeviceId,
        adapter.SubSysId,
        adapter.Revision,
        adapter.DedicatedVideoMemory,
        adapter.Flags,
        *driver,
        *runtimeVersion,
        *coreVersion,
        static_cast<std::uint64_t>(a_device.feature_level()),
        a_device.device()->GetNodeCount(),
        k_buildMode,
    };
    return sha256(std::as_bytes(std::span{values}));
}

/// @brief Digest を固定長の小文字 16 進表現にして Cache File 名に使う
std::string cache_filename(const PipelineDigest& a_digest)
{
    constexpr std::string_view k_hex = "0123456789abcdef";
    std::string name;
    name.reserve(a_digest.size() * 2 + k_extension.size());
    for (const auto byte : a_digest)
    {
        const auto value = std::to_integer<unsigned int>(byte);
        name += k_hex[value >> 4];
        name += k_hex[value & 15];
    }
    name += k_extension;
    return name;
}

/// @brief Cache 専用名を持つ File だけを容量管理の対象にする
bool is_cache_entry(std::string_view a_name)
{
    constexpr auto k_stemSize = PipelineDigest{}.size() * 2;
    return a_name.size() == k_stemSize + k_extension.size() && a_name.ends_with(k_extension) &&
           a_name.substr(0, k_stemSize).find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

/// @brief 保存後の容量と件数を超える分だけ古い成果物から回収する。呼出元は排他 File を保持する
bool reserve_cache_space(IFileSystem& a_files, const Path& a_target, std::size_t a_newSize)
{
    auto entries = a_files.list_directory(a_target.parent());
    if (!entries.has_value())
    {
        return false;
    }
    struct Entry final
    {
        Path path;
        FileInfo info;
    };
    std::vector<Entry> candidates;
    std::uint64_t totalSize = a_newSize;
    for (auto& entry : *entries.try_value())
    {
        if (entry.utf8() == a_target.utf8() || !is_cache_entry(entry.filename()))
        {
            continue;
        }
        auto info = a_files.stat(entry);
        if (!info.has_value())
        {
            return false;
        }
        const auto& file = *info.try_value();
        if (!file || file->type != FileType::Regular)
        {
            continue;
        }
        // 長さの上限を超えた Cache は読み込まず、容量を足し込む前に回収する
        if (file->size > k_headerSize + k_maxBlobSize)
        {
            if (!a_files.remove(entry).has_value())
            {
                return false;
            }
            continue;
        }
        totalSize += file->size;
        candidates.push_back({std::move(entry), *file});
    }
    std::ranges::sort(candidates, {}, [](const Entry& a_entry) { return a_entry.info.modifiedNanoseconds; });

    auto count = candidates.size() + 1;
    for (const auto& entry : candidates)
    {
        if (count <= k_maxEntries && totalSize <= k_maxCacheSize)
        {
            break;
        }
        // 読取りに伴って File 時刻は書き換えない。最後に保存した時刻を使って回収する
        if (!a_files.remove(entry.path).has_value())
        {
            return false;
        }
        totalSize -= entry.info.size;
        --count;
    }
    return true;
}

/// @brief CachedPSO を外して再試行してよい、互換性または引数の拒否だけを判定する
bool is_cache_rejection(HRESULT a_result)
{
    return a_result == D3D12_ERROR_ADAPTER_NOT_FOUND || a_result == D3D12_ERROR_DRIVER_VERSION_MISMATCH ||
           a_result == E_INVALIDARG || a_result == DXGI_ERROR_UNSUPPORTED || a_result == E_NOTIMPL;
}
} // namespace

std::optional<PipelineDigest> sha256(std::span<const std::byte> a_bytes) noexcept
{
    if (a_bytes.size() > (std::numeric_limits<ULONG>::max)())
    {
        return std::nullopt;
    }
    PipelineDigest digest{};
    // CNG の固定 Algorithm Handle を使い、Process で共有する可変 Provider を持たない
    const auto status = BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                                   reinterpret_cast<PUCHAR>(const_cast<std::byte*>(a_bytes.data())),
                                   static_cast<ULONG>(a_bytes.size()), reinterpret_cast<PUCHAR>(digest.data()),
                                   static_cast<ULONG>(digest.size()));
    return BCRYPT_SUCCESS(status) ? std::optional{digest} : std::nullopt;
}

DX12PipelineDiskCache::DX12PipelineDiskCache(const DX12RenderDevice& a_device, const Path& a_directory)
{
    if (a_directory.is_empty())
    {
        return;
    }
    try
    {
        const auto identity = device_identity(a_device);
        auto files = create_windows_file_system();
        if (a_directory.is_absolute() && identity && files.has_value())
        {
            m_directory = a_directory;
            m_identity = *identity;
            m_files = files.take_value();
            return;
        }
    }
    catch (const std::bad_alloc&)
    {
        // 選択的な Cache の確保に失敗しても D3D12 の通常生成を使えるようにする
    }
    ++m_statistics.loadFailures;
}

const DX12PipelineDiskCacheStatistics& DX12PipelineDiskCache::statistics() const noexcept
{
    return m_statistics;
}

std::optional<PipelineDigest> DX12PipelineDiskCache::entry_digest(std::string_view a_key) const
{
    std::string input(k_magic);
    input.append(reinterpret_cast<const char*>(m_identity.data()), m_identity.size());
    input.append(a_key);
    return sha256(std::as_bytes(std::span{input}));
}

std::vector<std::byte> DX12PipelineDiskCache::load(const Path& a_file, const PipelineDigest& a_digest)
{
    auto info = m_files->stat(a_file);
    if (info.has_value() && !*info.try_value())
    {
        return {};
    }
    if (info.has_value() && (*info.try_value())->type == FileType::Regular)
    {
        auto read = m_files->read_all(a_file, k_headerSize + k_maxBlobSize);
        if (read.has_value() && read.try_value()->size() > k_headerSize)
        {
            auto& bytes = *read.try_value();
            const auto magic = std::as_bytes(std::span{k_magic});
            const auto digest = sha256(std::span<const std::byte>(bytes).subspan(k_headerSize));
            if (digest && std::ranges::equal(magic, std::span(bytes).first(k_magic.size())) &&
                std::ranges::equal(a_digest, std::span(bytes).subspan(k_magic.size(), a_digest.size())) &&
                std::ranges::equal(*digest, std::span(bytes).subspan(k_magic.size() + a_digest.size(), digest->size())))
            {
                return read.take_value();
            }
        }
    }
    ++m_statistics.loadFailures;
    return {};
}

bool DX12PipelineDiskCache::save(const Path& a_file, const PipelineDigest& a_digest, ID3D12PipelineState& a_state)
{
    Microsoft::WRL::ComPtr<ID3DBlob> blob;
    if (FAILED(a_state.GetCachedBlob(&blob)) || !blob || !blob->GetBufferPointer() || blob->GetBufferSize() == 0 ||
        blob->GetBufferSize() > k_maxBlobSize)
    {
        return false;
    }
    const std::span payload(static_cast<const std::byte*>(blob->GetBufferPointer()), blob->GetBufferSize());
    return save_payload(a_file, a_digest, payload);
}

std::optional<std::uint64_t> compiler_file_version(HMODULE a_module)
{
    return file_version(a_module);
}

std::vector<std::byte> DX12PipelineDiskCache::read_payload(const PipelineDigest& a_digest)
{
    if (m_files)
    {
        auto file = m_directory.join(cache_filename(a_digest));
        if (file.has_value())
        {
            auto bytes = load(*file.try_value(), a_digest);
            if (!bytes.empty())
            {
                bytes.erase(bytes.begin(), bytes.begin() + k_headerSize);
                return bytes;
            }
        }
    }
    return {};
}

void DX12PipelineDiskCache::write_payload(const PipelineDigest& a_digest, std::span<const std::byte> a_payload)
{
    if (m_files)
    {
        auto file = m_directory.join(cache_filename(a_digest));
        if (!file.has_value() || !save_payload(*file.try_value(), a_digest, a_payload))
        {
            ++m_statistics.saveFailures;
        }
    }
}

bool DX12PipelineDiskCache::save_payload(const Path& a_file, const PipelineDigest& a_digest,
                                         std::span<const std::byte> payload)
{
    if (payload.empty() || payload.size() > k_maxBlobSize)
    {
        return false;
    }
    const auto digest = sha256(payload);
    if (!digest || !m_files->create_directories(m_directory).has_value())
    {
        return false;
    }

    auto directory = m_files->stat(m_directory);
    auto lockPath = m_directory.join("write.lock");
    if (!directory.has_value() || !*directory.try_value() || (*directory.try_value())->type != FileType::Directory ||
        !lockPath.has_value())
    {
        return false;
    }
    // 別 Process と書込みが競合した場合は、この回の保存を省略する
    auto lock =
        m_files->open(*lockPath.try_value(), {FileAccess::Write, FileCreation::OpenAlways, false, false, false});
    if (!lock.has_value() || !reserve_cache_space(*m_files, a_file, k_headerSize + payload.size()))
    {
        return false;
    }

    std::vector<std::byte> bytes;
    bytes.reserve(k_headerSize + payload.size());
    const auto magic = std::as_bytes(std::span{k_magic});
    bytes.insert(bytes.end(), magic.begin(), magic.end());
    bytes.insert(bytes.end(), a_digest.begin(), a_digest.end());
    bytes.insert(bytes.end(), digest->begin(), digest->end());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return m_files->replace_file(a_file, bytes).has_value();
}

template <class Desc, class Create>
HRESULT DX12PipelineDiskCache::create_pipeline(ID3D12Device& a_device, std::string_view a_key, Desc a_desc,
                                               ID3D12PipelineState** a_output, Create a_create)
{
    const auto createNative = [&]
    {
        const auto start = std::chrono::steady_clock::now();
        const auto result = a_create(a_desc);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        m_statistics.creationNanoseconds +=
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
        return result;
    };
    // 設定の同一性を証明できない PSO に共通の File を割り当てない
    if (!m_files || a_key.empty())
    {
        return createNative();
    }

    std::optional<PipelineDigest> key;
    std::optional<Path> path;
    std::vector<std::byte> bytes;
    try
    {
        key = entry_digest(a_key);
        if (key)
        {
            if (auto entry = m_directory.join(cache_filename(*key)); entry.has_value())
            {
                path = entry.take_value();
                bytes = load(*path, *key);
            }
        }
    }
    catch (const std::bad_alloc&)
    {
        ++m_statistics.loadFailures;
    }

    if (!bytes.empty())
    {
        const auto payload = std::span<const std::byte>(bytes).subspan(k_headerSize);
        a_desc.CachedPSO = {payload.data(), payload.size()};
        const auto result = createNative();
        if (SUCCEEDED(result))
        {
            ++m_statistics.hits;
            return result;
        }

        // Device Lost と Memory 不足は Cache と無関係な失敗として保持する
        if (const auto removed = a_device.GetDeviceRemovedReason(); FAILED(removed))
        {
            return removed;
        }
        if (!is_cache_rejection(result))
        {
            return result;
        }
        ++m_statistics.rejected;
    }

    ++m_statistics.misses;
    a_desc.CachedPSO = {};
    const auto result = createNative();
    if (SUCCEEDED(result) && path && *a_output)
    {
        try
        {
            if (!save(*path, *key, **a_output))
            {
                ++m_statistics.saveFailures;
            }
        }
        catch (const std::bad_alloc&)
        {
            ++m_statistics.saveFailures;
        }
    }
    return result;
}

HRESULT DX12PipelineDiskCache::create_graphics(ID3D12Device& a_device, std::string_view a_key,
                                               D3D12_GRAPHICS_PIPELINE_STATE_DESC a_desc,
                                               ID3D12PipelineState** a_output)
{
    return create_pipeline(a_device, a_key, a_desc, a_output, [&](const auto& a_native)
    {
        return a_device.CreateGraphicsPipelineState(&a_native, IID_PPV_ARGS(a_output));
    });
}

HRESULT DX12PipelineDiskCache::create_compute(ID3D12Device& a_device, std::string_view a_key,
                                              D3D12_COMPUTE_PIPELINE_STATE_DESC a_desc,
                                              ID3D12PipelineState** a_output)
{
    return create_pipeline(a_device, a_key, a_desc, a_output, [&](const auto& a_native)
    {
        return a_device.CreateComputePipelineState(&a_native, IID_PPV_ARGS(a_output));
    });
}
} // namespace cue::dx12
