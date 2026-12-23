#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include <wrl/client.h>

#include <DX12/DX12DescriptorAllocator.h>
#include <Foundation/Result.h>
#include <RHI/GpuResource.h>

namespace cue::dx12
{
class DX12RenderDevice;
class DX12GpuResource;

/// @brief FrameGraph の既存 View 名と RHI の用途を共通化する
using DX12ViewType = GpuViewType;

/// @brief View の用途と世代付き Slot を識別する非所有 Handle
struct DX12ViewHandle final
{
    DX12DescriptorHandle descriptor;
    DX12ViewType type = DX12ViewType::RenderTarget;

    /// @brief Slot が割り当てられた Handle か判定する
    [[nodiscard]] bool is_valid() const noexcept
    {
        return descriptor.is_valid();
    }
};

/// @brief 所有者の Lease 内でだけ使う。UAV の CPU Handle は非可視 Heap を指す
struct DX12ViewBinding final
{
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    ID3D12DescriptorHeap *heap = nullptr;
    // UAV の Clear 型を決める。Structured Buffer は UNKNOWN を使う
    DXGI_FORMAT uavFormat = DXGI_FORMAT_UNKNOWN;
};

/// @brief Texture の View 範囲を指定する
struct DX12TextureViewDesc final
{
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // UNKNOWN は Resource の Format を使う
    std::uint32_t firstMip = 0;
    std::uint32_t mipCount = 0; // 0 は書き込み時に 1、SRV では残りの Mip 全体
    std::uint32_t firstSlice = 0;
    // 0 は残り全体。3D の RTV、UAV は指定 Mip の奥行き、3D の SRV は常に全体
    std::uint32_t sliceCount = 0;
};

/// @brief Buffer と Texture の View の検証、生成と Descriptor Slot 操作を集約する
///
/// Native Device は保持する。借用する Allocator より先に破棄する
/// Resource は所有せず、利用者が GPU 完了まで維持する
/// 別 Slot の操作は独立。同じ Slot の write と release は呼出側で直列化し、GPU 完了後に行う
class DX12ViewManager final
{
    struct CreateToken final
    {
    };

  public:
    /// @brief 検証済みの生成基盤を非所有で保持する
    DX12ViewManager(CreateToken, DX12RenderDevice &a_device, DX12DescriptorAllocator &a_rtv,
                    DX12DescriptorAllocator &a_srv, DX12DescriptorAllocator *a_dsv = nullptr) noexcept;

    /// @brief 同一 Device の RTV Heap と Shader 可視 SRV Heap を借用する
    ///
    /// UAV Clear 用の非可視 Heap は Backend から借りる。単独利用で省略した場合のみ内部に作る
    [[nodiscard]] static Result<std::unique_ptr<DX12ViewManager>> create(DX12RenderDevice &a_device,
                                                                         DX12DescriptorAllocator &a_rtv,
                                                                         DX12DescriptorAllocator &a_srv,
                                                                         DX12DescriptorAllocator *a_dsv = nullptr,
                                                                         DX12DescriptorAllocator *a_cpuViews = nullptr);

    /// @brief Slot の所有者が全 View を返却してから Manager を破棄する
    ~DX12ViewManager() = default;
    /// @brief 借用依存と Slot 管理の複製を禁止する
    DX12ViewManager(const DX12ViewManager &) = delete;
    /// @brief 借用依存と Slot 管理の複製を禁止する
    DX12ViewManager &operator=(const DX12ViewManager &) = delete;

    /// @brief 外部 Resource の Binding が確定する前に Slot だけを予約する
    ///
    /// 成功後は呼出側が release する。write 前の Slot を Command から使用しない
    [[nodiscard]] Result<DX12ViewHandle> reserve(DX12ViewType a_type);

    /// @brief Resource と View 範囲を検証して RTV を生成する
    [[nodiscard]] Result<DX12ViewHandle> create_rtv(ID3D12Resource &a_resource, DX12TextureViewDesc a_desc = {});

    /// @brief Resource と View 範囲を検証して SRV を生成する
    [[nodiscard]] Result<DX12ViewHandle> create_srv(ID3D12Resource &a_resource, DX12TextureViewDesc a_desc = {});

    /// @brief 指定 Mip と Slice への Shader 書き込み用に UAV を生成する
    [[nodiscard]] Result<DX12ViewHandle> create_uav(ID3D12Resource &a_resource, DX12TextureViewDesc a_desc = {});

    /// @brief Depth 専用 Texture に DSV を生成する
    [[nodiscard]] Result<DX12ViewHandle> create_dsv(ID3D12Resource &a_resource, DX12TextureViewDesc a_desc = {});

    /// @brief 次元に応じて Format と Mip、Slice の範囲を検証する
    [[nodiscard]] Result<void> validate_texture(ID3D12Resource &a_resource, DX12ViewType a_type,
                                                DX12TextureViewDesc a_desc = {}) const;

    /// @brief 全次元で有効な予約 Slot に書き込む。失敗時は既存の View を保持する
    [[nodiscard]] Result<void> write_texture(DX12ViewHandle a_handle, ID3D12Resource &a_resource,
                                             DX12TextureViewDesc a_desc = {});

    /// @brief 従来の二次元単体の契約で検証する
    [[nodiscard]] Result<void> validate_texture2d(ID3D12Resource &a_resource, DX12ViewType a_type,
                                                  DX12TextureViewDesc a_desc = {}) const;

    /// @brief 有効な予約 Slot へ View を記録し、検証失敗時は既存 Descriptor を保持する
    ///
    /// D3D12 の View 生成 API は HRESULT を返さず、Native 診断は Debug Layer が担う
    [[nodiscard]] Result<void> write_texture2d(DX12ViewHandle a_handle, ID3D12Resource &a_resource,
                                               DX12TextureViewDesc a_desc = {});

    /// @brief 利用者が GPU 完了を確認した Slot を返却する
    [[nodiscard]] Result<void> release(DX12ViewHandle a_handle);

    /// @brief UAV は Clear 用の非可視 Heap、それ以外は書き込み先の CPU Handle を借用する
    [[nodiscard]] Result<D3D12_CPU_DESCRIPTOR_HANDLE> cpu_handle(DX12ViewHandle a_handle) const;

    /// @brief Shader 可視 View の所属と世代を検証して Native GPU Handle を借用する
    [[nodiscard]] Result<D3D12_GPU_DESCRIPTOR_HANDLE> gpu_handle(DX12ViewHandle a_handle) const;

    /// @brief SRV を Bind する Heap を Manager の利用期間中だけ借用する
    [[nodiscard]] ID3D12DescriptorHeap *srv_heap() const noexcept;

    /// @brief Context の Device と同じ生成基盤か確認する
    [[nodiscard]] ID3D12Device *device() const noexcept;

  private:
    friend class DX12GpuResourcePool;

    /// @brief Pool が所有する Buffer の用途と範囲を検証し、共通 Heap に記録する
    [[nodiscard]] Result<DX12ViewHandle> create_buffer_view(DX12GpuResource &a_resource, GpuBufferViewDesc a_desc);

    /// @brief 用途に対応する借用 Allocator を選び、未知の用途を拒否する
    [[nodiscard]] DX12DescriptorAllocator *allocator(DX12ViewType a_type) const noexcept;

    /// @brief 検証済み範囲から Slot を割り当て、失敗時は返却する
    [[nodiscard]] Result<DX12ViewHandle> create_view(ID3D12Resource &a_resource, DX12ViewType a_type,
                                                     DX12TextureViewDesc a_desc);

    /// @brief 省略値を補い、Native View が受け付ける Texture と範囲へ限定する
    [[nodiscard]] Result<DX12TextureViewDesc> resolve_desc(ID3D12Resource &a_resource, DX12ViewType a_type,
                                                           DX12TextureViewDesc a_desc) const;

    struct ShaderSlot final
    {
        DX12ViewHandle view;
        DX12DescriptorHandle cpuUav;
        DXGI_FORMAT uavFormat = DXGI_FORMAT_UNKNOWN;
    };

    /// @brief 同じ Heap 内の用途違いや、再利用済みの Slot を拒否する
    [[nodiscard]] bool matches_locked(DX12ViewHandle a_handle) const noexcept;

    /// @brief Pool が Lease を照合した後に CPU / GPU の対と用途を取り出す
    [[nodiscard]] Result<DX12ViewBinding> borrow_binding(DX12ViewHandle a_handle) const;

    /// @brief 非可視 Heap に作った UAV を Shader 可視 Heap に複製する
    [[nodiscard]] Result<void> write_uav(DX12ViewHandle a_handle, ID3D12Resource &a_resource,
                                         const D3D12_UNORDERED_ACCESS_VIEW_DESC &a_desc,
                                         D3D12_CPU_DESCRIPTOR_HANDLE a_cpu);

    Microsoft::WRL::ComPtr<ID3D12Device> m_device;
    DX12DescriptorAllocator &m_rtv;
    DX12DescriptorAllocator &m_srv;
    DX12DescriptorAllocator *m_dsv = nullptr;
    std::unique_ptr<DX12DescriptorAllocator> m_ownedCpuViews;
    DX12DescriptorAllocator *m_cpuViews = nullptr;
    mutable std::mutex m_shaderMutex;
    std::vector<ShaderSlot> m_shaderSlots;
};
} // namespace cue::dx12
