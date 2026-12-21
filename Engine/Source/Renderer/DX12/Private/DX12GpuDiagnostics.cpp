#include "DX12GpuDiagnostics.h"

#include <algorithm>
#include <cstdio>
#include <new>

#include <Platform/Diagnostics.h>
#include <Profiler/GpuDiagnostics.h>
#include <Profiler/TimingTrace.h>

namespace cue::dx12
{
namespace
{
// GpuDiagnostics.hlsli と同じ 16 Byte のヘッダー、32 Byte のレコード 16 件
constexpr std::uint32_t k_capacity = 16;
using Packet = std::array<std::uint32_t, 4 + 8 * k_capacity>;

/// @brief 診断用の単一 Subresource だけを明示遷移する
void transition(ID3D12GraphicsCommandList &a_list, ID3D12Resource &a_resource, D3D12_RESOURCE_STATES a_before,
                D3D12_RESOURCE_STATES a_after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {&a_resource, 0, a_before, a_after};
    a_list.ResourceBarrier(1, &barrier);
}
} // namespace

/// @brief 確保に失敗した場合はコマンドを一切記録せず、呼出側の Pass にエラーを返す
Result<D3D12_GPU_VIRTUAL_ADDRESS> DX12GpuDiagnostics::begin(ID3D12Device &a_device, ID3D12GraphicsCommandList &a_list,
                                                            std::uint32_t a_pass)
{
    using Address = Result<D3D12_GPU_VIRTUAL_ADDRESS>;
    if (m_recording || m_submitted || m_count >= m_streams.size())
    {
        return Address::failure({ErrorCategory::InvalidState, "GpuDiagnostics.busy_or_limit"});
    }
    if (!m_reset)
    {
        auto upload = DX12GpuResource::create_buffer(a_device, {16, GpuMemoryUsage::Upload}, L"GPU diagnostic reset");
        if (!upload.has_value())
        {
            return Address::failure(*upload.try_error());
        }
        const std::array<std::byte, 16> zero{};
        auto written = (*upload.try_value())->write(0, zero);
        if (!written.has_value())
        {
            return Address::failure(*written.try_error());
        }
        m_reset = upload.take_value();
    }
    auto &stream = m_streams[m_count];
    if (!stream.output)
    {
        auto buffer = DX12GpuResource::create_buffer(a_device, {sizeof(Packet), GpuMemoryUsage::Default, true},
                                                     L"GPU diagnostic UAV");
        auto readback = DX12GpuResource::create_buffer(a_device, {sizeof(Packet), GpuMemoryUsage::Readback},
                                                       L"GPU diagnostic readback");
        if (!buffer.has_value() || !readback.has_value())
        {
            return Address::failure(!buffer.has_value() ? *buffer.try_error() : *readback.try_error());
        }
        stream.output = buffer.take_value();
        stream.readback = readback.take_value();
    }
    stream.pass = a_pass;
    auto &output = *stream.output->resource();
    transition(a_list, output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    a_list.CopyBufferRegion(&output, 0, m_reset->resource(), 0, 16);
    transition(a_list, output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_recording = true;
    return Address::success(output.GetGPUVirtualAddress());
}

/// @brief 出力 UAV からの Copy を先行 Dispatch と同一 Queue に記録する
void DX12GpuDiagnostics::finish_pass(ID3D12GraphicsCommandList &a_list) noexcept
{
    if (!m_recording)
    {
        return;
    }
    auto &stream = m_streams[m_count++];
    auto &output = *stream.output->resource();
    transition(a_list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    a_list.CopyBufferRegion(stream.readback->resource(), 0, &output, 0, sizeof(Packet));
    transition(a_list, output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    m_recording = false;
}

/// @brief 画像は接続中かつ間隔を指定したときだけ取得する。縮小に必要な走査線だけ転送する
void DX12GpuDiagnostics::capture(ID3D12Device &a_device, ID3D12GraphicsCommandList &a_list,
                                 ID3D12Resource &a_backBuffer)
{
#if defined(CUE_ENABLE_TRACYX)
    const auto serial = reserve_tracy_image(timing_trace_frame());
    if (!serial)
    {
        return;
    }
    const auto source = a_backBuffer.GetDesc();
    m_sourceWidth = static_cast<std::uint32_t>(source.Width);
    const double scale = (std::min)({1.0, 320.0 / m_sourceWidth, 180.0 / source.Height});
    // Tracy の DXT 圧縮は幅・高さとも 4 の倍数を要求する
    m_width = static_cast<std::uint16_t>(m_sourceWidth * scale) & ~3u;
    m_height = static_cast<std::uint16_t>(source.Height * scale) & ~3u;
    if (!m_width || !m_height)
    {
        return;
    }
    m_pitch = (m_sourceWidth * 4 + 511u) & ~511u;
    m_isBgra = source.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
    if (!m_image)
    {
        auto buffer = DX12GpuResource::create_buffer(a_device, {m_pitch * m_height, GpuMemoryUsage::Readback},
                                                     L"Tracy frame rows");
        if (!buffer.has_value())
        {
            return;
        }
        try
        {
            m_pixels.resize(m_width * m_height);
        }
        catch (const std::bad_alloc &)
        {
            return;
        }
        m_image = buffer.take_value();
    }
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = &a_backBuffer;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.pResource = m_image->resource();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint.Footprint = {source.Format, m_sourceWidth, 1, 1, m_pitch};
    transition(a_list, a_backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (std::uint32_t y = 0; y < m_height; ++y)
    {
        const auto row = ((2 * y + 1) * source.Height) / (2 * m_height);
        const D3D12_BOX box{0, row, 0, m_sourceWidth, row + 1, 1};
        to.PlacedFootprint.Offset = y * m_pitch;
        a_list.CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    }
    transition(a_list, a_backBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    m_serial = serial;
#else
    (void)a_device;
    (void)a_list;
    (void)a_backBuffer;
#endif
}

/// @brief 提出されなかった枠は次の collect で捨て、未初期化の Readback を通知しない
void DX12GpuDiagnostics::submitted() noexcept
{
    m_submitted = true;
    const auto frame = timing_trace_frame();
    m_frame = frame == k_unknownTimingFrame ? 0 : frame + 1;
#if defined(CUE_ENABLE_TRACYX)
    m_connection = tracy_connection_id();
    m_connected = tracy_is_connected();
#endif
}

/// @brief 完了した描画枠を Map し、同じ接続に限り Viewer へ転送する
void DX12GpuDiagnostics::collect(const FrameGraphPlan &a_plan) noexcept
{
    bool send = false;
#if defined(CUE_ENABLE_TRACYX)
    send = m_connected && tracy_is_connected() && m_connection == tracy_connection_id();
    if (send && m_submitted && m_serial)
    {
        void *data = nullptr;
        const D3D12_RANGE range{0, m_pitch * m_height};
        if (SUCCEEDED(m_image->resource()->Map(0, &range, &data)))
        {
            for (std::uint32_t y = 0; y < m_height; ++y)
            {
                const auto *row = static_cast<const std::uint32_t *>(data) + y * (m_pitch / 4);
                for (std::uint32_t x = 0; x < m_width; ++x)
                {
                    const auto color = row[((2 * x + 1) * m_sourceWidth) / (2 * m_width)];
                    m_pixels[y * m_width + x] =
                        m_isBgra ? (color & 0xff00ff00) | ((color & 0xff) << 16) | ((color >> 16) & 0xff) : color;
                }
            }
            const D3D12_RANGE written{};
            m_image->resource()->Unmap(0, &written);
            trace_tracy_image(m_serial, m_connection, m_pixels, m_width, m_height);
        }
    }
    m_serial = 0;
#endif
    for (std::size_t index = 0; m_submitted && index < m_count; ++index)
    {
        const auto &stream = m_streams[index];
        Packet words{};
        if (!stream.readback->read(0, std::as_writable_bytes(std::span(words))).has_value())
        {
            report_log("GPU", "GPU diagnostic readback failed", LogLevel::Warning);
            continue;
        }
        GpuDiagnostic record{m_frame, a_plan.id(), stream.pass};
        const auto &name = a_plan.passes()[stream.pass].name;
        std::snprintf(record.passName.data(), record.passName.size(), "%.95s", name.c_str());
        for (std::uint32_t i = 0; i < (std::min)(words[0], k_capacity); ++i)
        {
            const auto *entry = words.data() + 4 + 8 * i;
            record.isAssertion = entry[0] == 1;
            record.code = entry[1];
            record.thread = {entry[2], entry[3], entry[4]};
            record.values = {entry[5], entry[6], entry[7]};
            report_gpu_diagnostic(record, send);
        }
        if (words[0] > k_capacity)
        {
            record.isAssertion = false;
            record.code = 0;
            record.thread = {};
            record.values = {};
            record.dropped = words[0] - k_capacity;
            report_gpu_diagnostic(record, send);
        }
    }
    m_submitted = false;
    m_count = 0;
    m_recording = false;
}
} // namespace cue::dx12
