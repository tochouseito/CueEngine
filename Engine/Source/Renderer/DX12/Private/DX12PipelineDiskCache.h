#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <d3d12.h>

#include <Foundation/Path.h>
#include <Platform/FileSystem.h>

namespace cue::dx12
{
class DX12RenderDevice;

using PipelineDigest = std::array<std::byte, 32>;

/// @brief PSO 設定や Bytecode の同一性を比較できる SHA-256 を返す
[[nodiscard]] std::optional<PipelineDigest> sha256(std::span<const std::byte> a_bytes) noexcept;

/// @brief 実際に読み込んだ Module の File Version を返す
[[nodiscard]] std::optional<std::uint64_t> compiler_file_version(HMODULE a_module);

struct DX12PipelineDiskCacheStatistics final
{
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t rejected = 0;
    std::uint64_t loadFailures = 0;
    std::uint64_t saveFailures = 0;
    std::uint64_t creationNanoseconds = 0;
};

/// @brief D3D12 の環境依存 Blob を通常の PSO 生成に任意で利用する
/// 同じ Device の Manager が所有し、生成・統計参照は Manager の Lock で直列化する
/// 別 Process からの保存は Directory 内の排他 File と原子的な置換で制御する
class DX12PipelineDiskCache final
{
public:
    /// @brief Adapter・Driver・Runtime を識別できる場合に、専用 Directory の Cache を有効にする
    /// 保存先は絶対 Path とする。空の Path は無効を表す。Directory は初回保存まで作らない
    DX12PipelineDiskCache(const DX12RenderDevice& a_device, const Path& a_directory);

    /// @brief 同じ検証・容量・原子的な公開を Shader 専用 Directory に適用する
    [[nodiscard]] std::vector<std::byte> read_payload(const PipelineDigest& a_digest);
    void write_payload(const PipelineDigest& a_digest, std::span<const std::byte> a_payload);

    /// @brief Graphics PSO を生成し、Cache が利用できない場合は通常生成の結果を返す
    [[nodiscard]] HRESULT create_graphics(ID3D12Device& a_device, std::string_view a_key,
                                          D3D12_GRAPHICS_PIPELINE_STATE_DESC a_desc, ID3D12PipelineState** a_output);

    /// @brief Compute PSO を Graphics と共通の Cache 規則で生成する
    [[nodiscard]] HRESULT create_compute(ID3D12Device& a_device, std::string_view a_key,
                                         D3D12_COMPUTE_PIPELINE_STATE_DESC a_desc, ID3D12PipelineState** a_output);

    /// @brief Manager の Lock 中だけ統計値を参照する
    [[nodiscard]] const DX12PipelineDiskCacheStatistics& statistics() const noexcept;

private:
    /// @brief Adapter 識別と確定した PSO 設定の組を、Cache の識別子へまとめる
    [[nodiscard]] std::optional<PipelineDigest> entry_digest(std::string_view a_key) const;

    /// @brief Engine のヘッダーと Blob が検証できた Cache File を読み込む
    [[nodiscard]] std::vector<std::byte> load(const Path& a_file, const PipelineDigest& a_digest);

    /// @brief 有効な生成結果を容量上限内の Cache として公開する
    [[nodiscard]] bool save(const Path& a_file, const PipelineDigest& a_digest, ID3D12PipelineState& a_state);

    /// @brief PSO と Shader が共通に使う上限付きの保存処理
    [[nodiscard]] bool save_payload(const Path& a_file, const PipelineDigest& a_digest,
                                    std::span<const std::byte> a_payload);

    /// @brief Cache 付き生成を試し、対応外・不一致の場合に通常生成へ戻す
    template <class Desc, class Create>
    [[nodiscard]] HRESULT create_pipeline(ID3D12Device& a_device, std::string_view a_key, Desc a_desc,
                                          ID3D12PipelineState** a_output, Create a_create);

    DX12PipelineDiskCacheStatistics m_statistics;
    Path m_directory;
    PipelineDigest m_identity{};
    std::unique_ptr<IFileSystem> m_files;
};
} // namespace cue::dx12
