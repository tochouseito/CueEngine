#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12GpuResource.h>
#include <SceneRender/SceneRenderer.h>

namespace cue::dx12
{
/// @brief 同じ GPU 枠と View の再利用まで、レート画像と転送元を一組で保持する
struct SceneRateImage final
{
    std::unique_ptr<DX12GpuResource> texture;
    std::unique_ptr<DX12GpuResource> upload;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    SceneShadingRateSettings settings;
    // 矩形のレート画像を作った時点で、丸め後の範囲を Pixel 単位で記録する
    std::array<std::uint32_t, 4> tileRect{};
    std::array<std::uint32_t, 4> appliedRect{};
    SceneShadingRate appliedRate = SceneShadingRate::Full;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

/// @brief MeshPass の間だけ有効になる VRS。未対応経路、早期終了や例外でも次の描画へ伝播させない
class SceneRateScope final
{
  public:
    /// @brief 適用を要求するまで List も画像も取得しない
    SceneRateScope() = default;
    SceneRateScope(const SceneRateScope &) = delete;
    SceneRateScope &operator=(const SceneRateScope &) = delete;

    /// @brief Game UI や後続 Pass が使う通常レートへ戻す
    ~SceneRateScope()
    {
        if (m_list)
        {
            if (m_image)
            {
                m_list->RSSetShadingRateImage(nullptr);
                transition(D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            }
            m_list->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);
        }
    }

    /// @brief 1 回だけ呼び出す。Fence 完了済みの枠を借用し、資源の所有は呼出側に残す
    [[nodiscard]] Result<void> apply(ID3D12Device &a_device, DX12FrameGraphContext &a_context,
                                     const SceneShadingRateSettings &a_settings, std::uint32_t a_tier,
                                     std::uint32_t a_tile, std::uint32_t a_width, std::uint32_t a_height,
                                     SceneRateImage &a_cache)
    {
        if (a_settings.rate == SceneShadingRate::Full || !a_tier || (a_settings.isRegional && a_tier < 2))
        {
            return Result<void>::success();
        }
        const auto rate = a_settings.rate == SceneShadingRate::Horizontal2 ? D3D12_SHADING_RATE_2X1
                        : a_settings.rate == SceneShadingRate::Vertical2 ? D3D12_SHADING_RATE_1X2
                                                                         : D3D12_SHADING_RATE_2X2;
        if (FAILED(a_context.command_list().QueryInterface(IID_PPV_ARGS(&m_list))))
        {
            return Result<void>::success();
        }
        if (!a_settings.isRegional)
        {
            m_list->RSSetShadingRate(rate, nullptr);
            a_cache.appliedRate = a_settings.rate;
            a_cache.appliedRect = {0, 0, a_width, a_height};
            return Result<void>::success();
        }
        if (!a_tile || !a_width || !a_height)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "MeshPass.shading_rate.tile"});
        }

        // 領域や解像度が変わったときだけ、正規化座標からタイルごとのレート表を作り直す
        if (!a_cache.texture || a_cache.settings != a_settings || a_cache.width != a_width || a_cache.height != a_height)
        {
            SceneRateImage next;
            next.settings = a_settings;
            next.width = a_width;
            next.height = a_height;
            const auto columns = 1 + (a_width - 1) / a_tile;
            const auto rows = 1 + (a_height - 1) / a_tile;
            auto texture = DX12GpuResource::create_texture2d(
                a_device, {columns, rows, 1, GpuTextureFormat::R8Uint}, L"CueEngine Mesh Shading Rate");
            if (!texture.has_value())
            {
                return Result<void>::failure(*texture.try_error());
            }
            next.texture = texture.take_value();
            const auto desc = next.texture->resource()->GetDesc();
            UINT64 bytes = 0;
            a_device.GetCopyableFootprints(&desc, 0, 1, 0, &next.footprint, nullptr, nullptr, &bytes);
            auto upload = DX12GpuResource::create_buffer(a_device, {bytes, GpuMemoryUsage::Upload},
                                                          L"CueEngine Mesh Shading Rate Upload");
            if (!upload.has_value())
            {
                return Result<void>::failure(*upload.try_error());
            }
            next.upload = upload.take_value();
            std::vector<std::byte> pixels(static_cast<std::size_t>(bytes));
            next.tileRect = {a_width, a_height, 0u, 0u};
            for (std::uint32_t y = 0; y < rows; ++y)
            {
                for (std::uint32_t x = 0; x < columns; ++x)
                {
                    // 端数タイルでも、画面内に残る範囲の中心を使う
                    const auto center = [a_tile](std::uint32_t a_index, std::uint32_t a_size)
                    {
                        const auto start = a_index * a_tile;
                        const auto end = (std::min)(start + a_tile, a_size);
                        return static_cast<float>(start + end) * 0.5f / static_cast<float>(a_size);
                    };
                    if (std::abs(center(x, a_width) - a_settings.center[0]) <= a_settings.size[0] * 0.5f &&
                        std::abs(center(y, a_height) - a_settings.center[1]) <= a_settings.size[1] * 0.5f)
                    {
                        pixels[y * next.footprint.Footprint.RowPitch + x] = static_cast<std::byte>(rate);
                        auto &rect = next.tileRect;
                        rect[0] = (std::min)(rect[0], x * a_tile);
                        rect[1] = (std::min)(rect[1], y * a_tile);
                        rect[2] = (std::min)(a_width, (x + 1) * a_tile);
                        rect[3] = (std::min)(a_height, (y + 1) * a_tile);
                    }
                }
            }
            auto written = next.upload->write(0, pixels);
            if (!written.has_value())
            {
                return written;
            }
            a_cache = std::move(next);
        }
        // 記録を破棄した後の再試行も同じ初期状態で成立するよう、画像転送と使用を同じ List に閉じる
        m_image = a_cache.texture->resource();
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.pResource = a_cache.upload->resource();
        src.PlacedFootprint = a_cache.footprint;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = m_image;
        transition(D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE);
        constexpr D3D12_SHADING_RATE_COMBINER k_combiners[] = {
            D3D12_SHADING_RATE_COMBINER_PASSTHROUGH, D3D12_SHADING_RATE_COMBINER_OVERRIDE};
        m_list->RSSetShadingRate(D3D12_SHADING_RATE_1X1, k_combiners);
        m_list->RSSetShadingRateImage(m_image);
        a_cache.appliedRate = a_settings.rate;
        a_cache.appliedRect = a_cache.tileRect;
        return Result<void>::success();
    }

  private:
    /// @brief 単一 Mip のレート画像をコピーとラスタライザーの間で受け渡す
    void transition(D3D12_RESOURCE_STATES a_before, D3D12_RESOURCE_STATES a_after) noexcept
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {m_image, 0, a_before, a_after};
        m_list->ResourceBarrier(1, &barrier);
    }

    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList5> m_list;
    ID3D12Resource *m_image = nullptr;
};
} // namespace cue::dx12
