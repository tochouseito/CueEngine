#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include <d3d12.h>
#include <wrl/client.h>

#include <Foundation/Result.h>
#include <RHI/GpuResource.h>

namespace cue::dx12
{
class DX12PlacedResourceAllocator;

/// @brief 型付き Format を生成時と View、PSO、Graph の照合で共有する
[[nodiscard]] DXGI_FORMAT native_texture_format(GpuTextureFormat a_format) noexcept;

/// @brief Depth の SRV と DSV を共用するときだけ型を遅延決定する
[[nodiscard]] DXGI_FORMAT native_resource_format(const GpuTexture2DDesc &a_desc) noexcept;

/// @brief Committed または Placed の Buffer／Texture を一意所有する
///
/// Native Pointer は本体の生存中だけ借用できる。生成、CPU アクセス、破棄は呼出側で同期する
/// GPU 提出後は最終参照の Fence 完了まで本体を破棄しない
class DX12GpuResource final : public IGpuResource
{
    struct CreateToken final
    {
    };

public:
    /// @brief create の内部でのみ未生成状態を構築する
    explicit DX12GpuResource(CreateToken, ID3D12Device &a_device) noexcept;

    /// @brief GPU アドレスを記録する前に作成元の Device と照合する
    [[nodiscard]] bool belongs_to(const ID3D12Device *a_device) const noexcept;

    /// @brief 用途に対応する Heap と初期 State で Buffer を生成する
    ///
    /// byteSize が 0 または用途が不正なら InvalidArgument を返し、部分生成物は公開しない
    [[nodiscard]] static Result<std::unique_ptr<DX12GpuResource>> create_buffer(
        ID3D12Device& a_device, GpuBufferDesc a_desc, std::wstring_view a_name = {});

    /// @brief 生成から破棄まで DXR 専用 State を保持する Default Buffer を所有する
    [[nodiscard]] static Result<std::unique_ptr<DX12GpuResource>> create_acceleration_structure(
        ID3D12Device &a_device, std::uint64_t a_bytes, std::wstring_view a_name);

    /// @brief Default Heap に一次元 Texture またはその配列を COMMON で生成する
    [[nodiscard]] static Result<std::unique_ptr<DX12GpuResource>> create_texture1d(
        ID3D12Device &a_device, GpuTexture1DDesc a_desc, std::wstring_view a_name = {});

    /// @brief Default Heap に三次元 Texture を COMMON で生成する
    [[nodiscard]] static Result<std::unique_ptr<DX12GpuResource>> create_texture3d(
        ID3D12Device &a_device, GpuTexture3DDesc a_desc, std::wstring_view a_name = {});

    /// @brief Default Heap に二次元 Texture を生成する
    ///
    /// 転送には Upload／Readback Buffer を使う。形状または形式が不正なら InvalidArgument を返す
    [[nodiscard]] static Result<std::unique_ptr<DX12GpuResource>> create_texture2d(
        ID3D12Device& a_device, GpuTexture2DDesc a_desc, std::wstring_view a_name = {});

    /// @brief 所有する Native Resource を解放する
    ~DX12GpuResource() override = default;

    DX12GpuResource(const DX12GpuResource&) = delete;
    DX12GpuResource& operator=(const DX12GpuResource&) = delete;

    /// @brief Resource の形状を返す
    [[nodiscard]] GpuResourceKind kind() const noexcept override;

    /// @brief Resource の Heap 用途を返す
    [[nodiscard]] GpuMemoryUsage memory_usage() const noexcept override;

    /// @brief Buffer の容量を返し、Texture では 0 を返す
    [[nodiscard]] std::uint64_t buffer_size() const noexcept;

    /// @brief Native Pointer が再利用されても実体を区別できる生成番号。0 の場合は Cache 対象外
    [[nodiscard]] std::uint64_t generation() const noexcept
    {
        return m_generation;
    }

    /// @brief Native Resource を本体の生存中だけ借用する
    [[nodiscard]] ID3D12Resource* resource() const noexcept;

    /// @brief Transient 用の Placed Resource か返す
    [[nodiscard]] bool is_placed() const noexcept;

    /// @brief Placed Resource の Heap を本体の生存中だけ借用する。Committed では nullptr
    [[nodiscard]] ID3D12Heap* placement_heap() const noexcept;

    /// @brief Placed Resource の Heap 内 Offset を返す。Committed では 0
    [[nodiscard]] std::uint64_t placement_offset() const noexcept;

    /// @brief Upload Buffer の指定範囲へ CPU Data を書き込む
    ///
    /// 範囲と用途を先に検証する。GPU が同範囲を参照中なら呼出側で同期する
    [[nodiscard]] Result<void> write(std::uint64_t a_offset, std::span<const std::byte> a_data);

    /// @brief Readback Buffer の指定範囲を CPU Data へ読み出す
    ///
    /// GPU の書き込み完了を Fence で確認してから呼ぶ。範囲と用途の失敗時は出力を変更しない
    [[nodiscard]] Result<void> read(std::uint64_t a_offset, std::span<std::byte> a_data);

private:
    friend class DX12PlacedResourceAllocator;
    friend class DX12SwapChain;
    friend class DX12RayQueryPipeline;

    /// @brief SwapChain の Back Buffer 群と通常 Resource で重複しない番号を発行する
    [[nodiscard]] static std::uint64_t allocate_generation() noexcept;

    /// @brief 通常 Buffer と DXR 専用 Buffer の所有・命名・失敗処理を共用する
    [[nodiscard]] static Result<std::unique_ptr<DX12GpuResource>> create_committed_buffer(
        ID3D12Device &a_device, GpuBufferDesc a_desc, std::wstring_view a_name, bool a_forRayTracing);

    /// @brief Buffer の Native 定義を検証して構築する
    [[nodiscard]] static Result<D3D12_RESOURCE_DESC> buffer_desc(GpuBufferDesc a_desc);

    /// @brief Texture の Native 定義を検証して構築する
    [[nodiscard]] static Result<D3D12_RESOURCE_DESC> texture2d_desc(GpuTexture2DDesc a_desc);

    /// @brief 次元ごとの寸法検証後に共通の Texture 生成を行う
    [[nodiscard]] static Result<std::unique_ptr<DX12GpuResource>> create_texture(
        ID3D12Device &a_device, GpuResourceKind a_kind, const GpuTexture2DDesc &a_desc, std::wstring_view a_name);

    // ComPtr より後に破棄し、Native Resource 解放後に Heap 領域を返す
    std::shared_ptr<void> m_placementLifetime;
    // Native Resource の所有参照。Placement の予約より先に破棄する
    Microsoft::WRL::ComPtr<ID3D12Resource> m_resource;
    // Resource の生存中に限り、Device の同一性確認だけに使う
    const ID3D12Device *m_device = nullptr;
    const std::uint64_t m_generation = allocate_generation();
    // Placed 資源の場合だけ、配置先 Heap を予約の生存中に借用する
    ID3D12Heap* m_placementHeap = nullptr;
    // 共有 Heap 内での配置開始 Byte 位置
    std::uint64_t m_placementOffset = 0;
    GpuResourceKind m_kind = GpuResourceKind::Buffer;
    GpuMemoryUsage m_memory = GpuMemoryUsage::Default;
    // Buffer の CPU 読み書き範囲を検証する生成時の容量
    std::uint64_t m_bufferSize = 0;
};
} // namespace cue::dx12
