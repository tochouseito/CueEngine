#include <DX12/DX12MainFrameGraph.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <d3d12sdklayers.h>
#include <psapi.h>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12DescriptorAllocator.h>
#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12GpuResourcePool.h>
#include <DX12/DX12PipelineManager.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>
#include <DX12/DX12SwapChain.h>
#include <DX12/DX12ViewManager.h>
#include <Foundation/GamePointer.h>
#include <Passes/PresentToSwapChainPass.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <Profiler/GpuDiagnostics.h>
#include <Profiler/TimingTrace.h>
#include <Profiler/TransferTrace.h>
#include <RHI/MeshPool.h>

#include "DX12GameUiPass.h"
#include "DX12SceneMaterials.h"
#include "GameUiCanvas.h"
#include "GameUiText.h"

namespace
{
/// @brief Slot 再利用と Shutdown で回収した標本が提出元 Frame と Queue を保持するか確認する
struct GpuTraceVerifier final
{
    std::array<cue::TimingTraceGpuRecord, 196> samples{};
    std::size_t count = 0;
    cue::TimingTraceSink sink{this, nullptr, nullptr, record};

    /// @brief GPU 記録だけを借用し、CPU Scope の時刻取得は追加しない
    GpuTraceVerifier()
    {
        cue::set_timing_trace_sink(&sink);
    }

    /// @brief Graph より長く生存し、失敗 Return でも借用を解除する
    ~GpuTraceVerifier()
    {
        cue::set_timing_trace_sink(nullptr);
    }

    /// @brief 一つの制御 Thread で完了 Pass の値だけを固定配列に保存する
    static void record(void *a_context, const cue::TimingTraceGpuRecord &a_record) noexcept
    {
        auto &owner = *static_cast<GpuTraceVerifier *>(a_context);
        if (a_record.kind == 2)
        {
            if (owner.count < owner.samples.size())
            {
                owner.samples[owner.count] = a_record;
                owner.samples[owner.count].name = "";
            }
            ++owner.count;
        }
    }
};

/// @brief 追加 Pass が Graph の Resource 宣言と記録契約を通ることを確認する
class TestPass final : public cue::FrameGraphPass
{
  public:
    /// @brief Graph の論理 Texture と実行回数を保持する
    TestPass(cue::FrameGraphResourceHandle a_color, int &a_count, bool &a_enabled, HRESULT a_setup = S_OK) noexcept
        : m_color(a_color), m_count(&a_count), m_enabled(&a_enabled), m_setup(a_setup)
    {
    }

    [[nodiscard]] const char *name() const noexcept override
    {
        return "AfterClear";
    }
    [[nodiscard]] cue::QueueType type() const noexcept override
    {
        return cue::QueueType::Graphics;
    }
    [[nodiscard]] bool is_enabled() const noexcept override
    {
        return *m_enabled;
    }
    [[nodiscard]] cue::Result<void> setup(cue::FrameGraphBuilder &) override
    {
        // 任意 Pass の生成だけを失敗させ、実際の Device を失わずに復旧経路を検証する
        if (FAILED(m_setup))
        {
            return cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, "TestPass.setup", m_setup});
        }
        return cue::Result<void>::success();
    }
    [[nodiscard]] cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        return a_builder.use(m_color, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::ShaderRead);
    }
    [[nodiscard]] cue::Result<void> execute(cue::FrameGraphContext &a_context) override
    {
        if (a_context.command_context().type() != cue::QueueType::Graphics)
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "TestPass.execute"});
        }
        ++*m_count;
        return cue::Result<void>::success();
    }

  private:
    cue::FrameGraphResourceHandle m_color;
    int *m_count = nullptr;
    bool *m_enabled = nullptr;
    HRESULT m_setup;
};

/// @brief Pool 所有 Buffer の世代付き Handle を Graph へ取り込む
class PoolPass final : public cue::FrameGraphPass
{
  public:
    /// @brief Pool の寿命を Graph より長く保つ呼出側から借用する
    PoolPass(cue::IGpuResourcePool &a_pool, cue::GpuResourceHandle a_handle, int &a_count) noexcept
        : m_pool(&a_pool), m_handle(a_handle), m_count(&a_count)
    {
    }

    [[nodiscard]] const char *name() const noexcept override
    {
        return "PoolRead";
    }
    [[nodiscard]] cue::QueueType type() const noexcept override
    {
        return cue::QueueType::Copy;
    }
    [[nodiscard]] cue::Result<void> setup(cue::FrameGraphBuilder &a_builder) override
    {
        auto result =
            a_builder.import_pool_buffer("PoolBuffer", *m_pool, m_handle, {64}, cue::FrameGraphResourceState::Common,
                                         cue::FrameGraphResourceState::Common);
        if (!result.has_value())
        {
            return cue::Result<void>::failure(*result.try_error());
        }
        m_buffer = result.take_value();
        return cue::Result<void>::success();
    }
    [[nodiscard]] cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        return a_builder.use(m_buffer, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::CopySource);
    }
    [[nodiscard]] cue::Result<void> execute(cue::FrameGraphContext &a_context) override
    {
        if (a_context.command_context().type() != cue::QueueType::Copy)
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "PoolPass.execute"});
        }
        ++*m_count;
        return cue::Result<void>::success();
    }

  private:
    cue::IGpuResourcePool *m_pool = nullptr;
    cue::GpuResourceHandle m_handle;
    cue::FrameGraphResourceHandle m_buffer;
    int *m_count = nullptr;
};

/// @brief Pool 所有 Texture を RenderTarget として使い、記録前の RTV 準備を通す
class PoolTexturePass final : public cue::FrameGraphPass
{
  public:
    PoolTexturePass(cue::IGpuResourcePool &a_pool, cue::GpuResourceHandle a_handle) noexcept
        : m_pool(&a_pool), m_handle(a_handle)
    {
    }

    [[nodiscard]] const char *name() const noexcept override
    {
        return "PoolTextureWrite";
    }
    [[nodiscard]] cue::QueueType type() const noexcept override
    {
        return cue::QueueType::Graphics;
    }
    [[nodiscard]] cue::Result<void> setup(cue::FrameGraphBuilder &a_builder) override
    {
        cue::GpuTexture2DDesc desc{64, 64};
        desc.isRenderTarget = true;
        desc.isShaderReadable = true;
        desc.clearColor = {0.1f, 0.2f, 0.3f, 1.0f};
        auto result =
            a_builder.import_pool_texture2d("PoolTexture", *m_pool, m_handle, desc,
                                            cue::FrameGraphResourceState::Common, cue::FrameGraphResourceState::Common);
        if (!result.has_value())
        {
            return cue::Result<void>::failure(*result.try_error());
        }
        m_texture = result.take_value();
        return cue::Result<void>::success();
    }
    [[nodiscard]] cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        return a_builder.use(m_texture, cue::FrameGraphAccess::Write, cue::FrameGraphResourceState::RenderTarget);
    }
    [[nodiscard]] cue::Result<void> execute(cue::FrameGraphContext &a_context) override
    {
        return a_context.clear_render_target(m_texture, {0.1f, 0.2f, 0.3f, 1.0f});
    }

  private:
    cue::IGpuResourcePool *m_pool = nullptr;
    cue::GpuResourceHandle m_handle;
    cue::FrameGraphResourceHandle m_texture;
};

/// @brief 同じ Pool Texture の ShaderRead 宣言で SRV の準備も通す
class PoolTextureReadPass final : public cue::FrameGraphPass
{
  public:
    [[nodiscard]] const char *name() const noexcept override
    {
        return "PoolTextureRead";
    }
    [[nodiscard]] cue::QueueType type() const noexcept override
    {
        return cue::QueueType::Graphics;
    }
    [[nodiscard]] cue::Result<void> setup(cue::FrameGraphBuilder &a_builder) override
    {
        auto result = a_builder.get_texture("PoolTexture");
        if (!result.has_value())
        {
            return cue::Result<void>::failure(*result.try_error());
        }
        m_texture = result.take_value();
        return cue::Result<void>::success();
    }
    [[nodiscard]] cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        return a_builder.use(m_texture, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::ShaderRead);
    }
    [[nodiscard]] cue::Result<void> execute(cue::FrameGraphContext &) override
    {
        return cue::Result<void>::success();
    }

  private:
    cue::FrameGraphResourceHandle m_texture;
};

/// @brief Pass 設定からの Compute PSO 生成と抽象 Context の Dispatch を確認する
class ComputePass final : public cue::FrameGraphPass
{
  public:
    /// @brief 実行回数を呼出側で検証する
    explicit ComputePass(int &a_count, cue::FrameGraphResourceHandle a_color = {}) noexcept
        : m_count(&a_count), m_color(a_color)
    {
    }

    /// @brief 診断に使う名前を返す
    [[nodiscard]] const char *name() const noexcept override
    {
        return "Compute";
    }
    /// @brief Compute List へ記録する
    [[nodiscard]] cue::QueueType type() const noexcept override
    {
        return cue::QueueType::Compute;
    }
    /// @brief Root、CS と PSO の生成を Builder に依頼する
    [[nodiscard]] cue::Result<void> setup(cue::FrameGraphBuilder &a_builder) override
    {
        cue::RootSignatureDesc signature;
        signature.parameters = {{cue::RootParameterType::UnorderedAccess, cue::ShaderVisibility::All, 0}};
        auto root = a_builder.create_root_signature(std::move(signature));
        if (!root.has_value())
        {
            return cue::Result<void>::failure(*root.try_error());
        }
        auto shader = a_builder.create_shader_blob(
            {"ComputeTest.CS", CUE_TEST_DIAGNOSTICS_PATH, "cs_main", cue::ShaderStage::Compute});
        if (!shader.has_value())
        {
            return cue::Result<void>::failure(*shader.try_error());
        }
        auto pipeline = a_builder.create_compute_pipeline({"ComputeTest.PSO", root.take_value(), shader.take_value()});
        if (!pipeline.has_value())
        {
            return cue::Result<void>::failure(*pipeline.try_error());
        }
        m_pipeline = pipeline.take_value();
        return cue::Result<void>::success();
    }
    /// @brief Graphics が使った Texture を Compute の ShaderRead へ遷移する
    [[nodiscard]] cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        return m_color.is_valid()
                   ? a_builder.use(m_color, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::ShaderRead)
                   : cue::Result<void>::success();
    }
    /// @brief 無効な Group 数を拒否してから一回の Dispatch を記録する
    [[nodiscard]] cue::Result<void> execute(cue::FrameGraphContext &a_context) override
    {
        if (a_context.command_context().type() != cue::QueueType::Compute)
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "ComputePass.execute"});
        }
        auto binding = a_context.set_compute_pipeline(m_pipeline);
        if (!binding.has_value())
        {
            return binding;
        }
        // Compute Queue では Mesh の記録を受け付けず、後続の Dispatch は有効なままにする
        if (a_context.bind_mesh({}, cue::MeshVertexOrigin::Page).has_value() ||
            a_context.draw_indexed_instanced(3, 1, 0, 0, 0).has_value() ||
            a_context.execute_indirect({{}, {}, 0, 0, 1, 32, cue::MeshIndirectKind::DispatchMesh, 5}).has_value())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "ComputePass.mesh"});
        }
        auto &native = static_cast<cue::dx12::DX12FrameGraphContext &>(a_context);
        if (native.bind_gpu_diagnostics(1).has_value() || !native.bind_gpu_diagnostics(0).has_value() ||
            native.bind_gpu_diagnostics(0).has_value())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "ComputePass.diagnostic_binding"});
        }
        if (a_context.dispatch(0, 1, 1).has_value())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "ComputePass.invalid_dispatch"});
        }
        auto dispatch = a_context.dispatch(1, 1, 1);
        if (dispatch.has_value())
        {
            ++*m_count;
        }
        return dispatch;
    }

  private:
    int *m_count = nullptr;
    cue::PipelineStateHandle m_pipeline;
    cue::FrameGraphResourceHandle m_color;
};

/// @brief VB の先頭に未使用頂点を置き、二通りの BaseVertex の扱いを同じ図形で照合する
struct MeshTestData final
{
    std::array<float, 12> positions{0, 0, 0, -0.4f, -0.5f, 0, 0, 0.5f, 0, 0.4f, -0.5f, 0};
    std::array<std::uint32_t, 3> indices{0, 1, 2};
    // 定数、DrawIndexed の引数、実行件数の順。IB は Upload 全体を基準にする
    std::array<std::uint32_t, 7> commands{1, 3, 1, sizeof(positions) / 4, 1, 0, 1};
};

/// @brief Copy Queue で引数と件数を同じ Default Buffer に格納する
class MeshUploadPass final : public cue::FrameGraphPass
{
  public:
    /// @brief 転送元はテストが全 Queue の完了まで保持する
    explicit MeshUploadPass(cue::IGpuResource &a_upload) : m_upload(a_upload) {}
    /// @brief 転送 Pass を実行順の検証で識別する
    [[nodiscard]] const char *name() const noexcept override { return "MeshUpload"; }
    /// @brief 転送専用 Queue に記録する
    [[nodiscard]] cue::QueueType type() const noexcept override { return cue::QueueType::Copy; }
    /// @brief 間接引数と件数を格納できる最小サイズで作成する
    [[nodiscard]] cue::Result<void> setup(cue::FrameGraphBuilder &a_builder) override
    {
        auto result = a_builder.create_transient_buffer("MeshCommands", {sizeof(MeshTestData::commands)});
        if (!result.has_value())
        {
            return cue::Result<void>::failure(*result.try_error());
        }
        m_buffer = result.take_value();
        return cue::Result<void>::success();
    }
    /// @brief 後続の読取に必要な転送先を宣言する
    [[nodiscard]] cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        return a_builder.use(m_buffer, cue::FrameGraphAccess::Write, cue::FrameGraphResourceState::CopyDestination);
    }
    /// @brief 両側の範囲超過を拒否し、最後に正しい範囲だけを転送する
    [[nodiscard]] cue::Result<void> execute(cue::FrameGraphContext &a_context) override
    {
        constexpr auto bytes = sizeof(MeshTestData::commands);
        constexpr auto offset = offsetof(MeshTestData, commands);
        if (a_context.copy_upload_buffer(m_upload, m_buffer, bytes, offset + 1).has_value() ||
            a_context.copy_upload_buffer(m_upload, m_buffer, bytes, offset, 1).has_value())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "MeshUpload.range"});
        }
        return a_context.copy_upload_buffer(m_upload, m_buffer, bytes, offset);
    }

  private:
    cue::IGpuResource &m_upload;
    cue::FrameGraphResourceHandle m_buffer;
};

/// @brief 直接描画と間接描画の結果を最終 BackBuffer の左右に残す
class MeshCommandPass final : public cue::FrameGraphPass
{
  public:
    /// @brief テストが保持する頂点と最終出力を借用する
    MeshCommandPass(cue::IGpuResource &a_upload, cue::FrameGraphResourceHandle a_target)
        : m_upload(a_upload), m_target(a_target) {}
    /// @brief 描画 Pass を実行順の検証で識別する
    [[nodiscard]] const char *name() const noexcept override { return "MeshCommands"; }
    /// @brief Graphics Queue から Copy の結果を参照する
    [[nodiscard]] cue::QueueType type() const noexcept override { return cue::QueueType::Graphics; }
    /// @brief Position だけの頂点入力と左右の切替用定数を用意する
    [[nodiscard]] cue::Result<void> setup(cue::FrameGraphBuilder &a_builder) override
    {
        cue::RootSignatureDesc signature;
        signature.parameters = {{cue::RootParameterType::Constants, cue::ShaderVisibility::Vertex, 0},
                                {cue::RootParameterType::ShaderResource, cue::ShaderVisibility::Vertex, 0}};
        auto root = a_builder.create_root_signature(std::move(signature));
        auto vs = a_builder.create_shader_blob({"MeshTest.VS", CUE_TEST_SHADER_PATH, "vs_mesh", cue::ShaderStage::Vertex});
        auto ps = a_builder.create_shader_blob({"MeshTest.PS", CUE_TEST_SHADER_PATH, "ps_mesh", cue::ShaderStage::Pixel});
        if (!root.has_value() || !vs.has_value() || !ps.has_value())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "MeshCommands.shaders"});
        }
        cue::GraphicsPipelineStateDesc desc;
        desc.name = "MeshTest.PSO";
        desc.rootSignature = root.take_value();
        desc.vertexShader = vs.take_value();
        desc.pixelShader = ps.take_value();
        desc.inputElements = {{"POSITION", 0, 0, 0, cue::VertexElementFormat::Float3}};
        auto pipeline = a_builder.create_graphics_pipeline(std::move(desc));
        if (!pipeline.has_value())
        {
            return cue::Result<void>::failure(*pipeline.try_error());
        }
        m_pipeline = pipeline.take_value();
        return cue::Result<void>::success();
    }
    /// @brief Copy 側からの同期と表示 Pass への受け渡しを定義する
    [[nodiscard]] cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        auto commands = a_builder.get_buffer("MeshCommands");
        if (!commands.has_value())
        {
            return cue::Result<void>::failure(*commands.try_error());
        }
        m_buffer = commands.take_value();
        auto read = a_builder.use(m_buffer, cue::FrameGraphAccess::Read, cue::FrameGraphResourceState::IndirectArgument);
        if (!read.has_value())
        {
            return read;
        }
        return a_builder.use(m_target, cue::FrameGraphAccess::Write, cue::FrameGraphResourceState::RenderTarget);
    }
    /// @brief 不正な入力を拒否した後も左右の三角形が描画できることを検証する
    [[nodiscard]] cue::Result<void> execute(cue::FrameGraphContext &a_context) override
    {
        cue::MeshDrawRange range;
        range.vertices[0] = {&m_upload, sizeof(MeshTestData::positions), 3 * sizeof(float)};
        range.indices = {&m_upload, offsetof(MeshTestData, commands), sizeof(std::uint32_t)};
        range.indexFormat = cue::MeshIndexFormat::Uint32;
        range.firstIndex = offsetof(MeshTestData, indices) / sizeof(std::uint32_t);
        range.indexCount = 3;
        range.baseVertex = 1;
        // 失敗した Mesh 設定では半端な IA 状態を残さない
        auto invalidRange = range;
        invalidRange.vertices[0].stride = 0;
        auto invalidIndex = range;
        invalidIndex.indices.byteSize = sizeof(MeshTestData) + sizeof(std::uint32_t);
        constexpr std::array left{0u};
        if (!a_context.set_graphics_pipeline(m_pipeline).has_value() ||
            !a_context.set_render_target(m_target).has_value() ||
            !a_context.set_viewport_scissor(64, 64).has_value() ||
            !a_context.set_root_constants(0, left).has_value() ||
            a_context.bind_external_buffer_srv(m_upload, 1, sizeof(MeshTestData)).has_value() ||
            a_context.bind_external_buffer_srv(m_upload, 1, 1).has_value() ||
            a_context.bind_external_buffer_srv(m_upload, 0).has_value() ||
            !a_context.bind_external_buffer_srv(m_upload, 1, offsetof(MeshTestData, indices)).has_value() ||
            a_context.bind_mesh(invalidRange, cue::MeshVertexOrigin::Page).has_value() ||
            a_context.bind_mesh(invalidIndex, cue::MeshVertexOrigin::Page).has_value() ||
            a_context.draw_indexed_instanced(3, 1, range.firstIndex, 0, 0).has_value() ||
            !a_context.bind_mesh(range, cue::MeshVertexOrigin::Mesh).has_value() ||
            a_context.draw_indexed_instanced(3, 1, range.firstIndex, 1, 0).has_value() ||
            a_context.draw_indexed_instanced(4, 1, range.firstIndex, 0, 0).has_value() ||
            !a_context.draw_indexed_instanced(3, 1, range.firstIndex, 0, 0).has_value())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "MeshCommands.direct"});
        }

        const cue::FrameGraphMeshCommands commands{m_buffer, m_buffer, 0, 24, 1, 24};
        if (a_context.execute_indirect(commands).has_value() ||
            !a_context.bind_mesh(range, cue::MeshVertexOrigin::Page).has_value())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "MeshCommands.origin"});
        }
        // 失敗後も有効な Binding を維持し、範囲外、未宣言、Stage 不一致を記録前に拒否する
        for (const cue::FrameGraphMeshCommands invalid : std::array<cue::FrameGraphMeshCommands, 8>{{
                 {m_buffer, m_buffer, 0, 24, 2, 24}, {m_buffer, m_buffer, 0, 28, 1, 24},
                 {m_buffer, m_buffer, 1, 24, 1, 24}, {m_buffer, m_buffer, 0, 1, 1, 24},
                 {m_buffer, m_buffer, 0, 24, 1, 20}, {m_target, m_buffer, 0, 24, 1, 24},
                 {m_buffer, {}, 0, 24, 1, 24}, {m_buffer, m_buffer, 0, 24, 1, 16, cue::MeshIndirectKind::DispatchMesh}}})
        {
            if (a_context.execute_indirect(invalid).has_value())
            {
                return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "MeshCommands.invalid"});
            }
        }
        auto drawn = a_context.execute_indirect(commands);
        if (!drawn.has_value())
        {
            return drawn;
        }
        if (a_context.draw_indexed_instanced(3, 1, range.firstIndex, 1, 0).has_value())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "MeshCommands.stale_root"});
        }
        return cue::Result<void>::success();
    }

  private:
    cue::IGpuResource &m_upload;
    cue::FrameGraphResourceHandle m_target;
    cue::FrameGraphResourceHandle m_buffer;
    cue::PipelineStateHandle m_pipeline;
};

/// @brief Pass 自身の setup で作った RenderTexture に色を書き込む
class ProduceColorPass final : public cue::FrameGraphPass
{
  public:
    /// @brief 最終出力へつながらない同形状の Pass も同じ条件で宣言する
    explicit ProduceColorPass(bool a_isUnused = false) noexcept : m_isUnused(a_isUnused) {}

    [[nodiscard]] bool allows_native_render_pass() const noexcept override
    {
        return true;
    }

    [[nodiscard]] const char *name() const noexcept override
    {
        return m_isUnused ? "DeadColor" : "ProduceColor";
    }
    [[nodiscard]] cue::QueueType type() const noexcept override
    {
        return cue::QueueType::Graphics;
    }
    [[nodiscard]] cue::Result<void> setup(cue::FrameGraphBuilder &a_builder) override
    {
        cue::GpuTexture2DDesc desc{64, 64};
        desc.clearColor = {0.8f, 0.1f, 0.3f, 1.0f};
        auto result = a_builder.create_inferred_texture2d(m_isUnused ? "DeadOutput" : "PassAOutput", desc);
        if (!result.has_value())
        {
            return cue::Result<void>::failure(*result.try_error());
        }
        m_output = result.take_value();
        return cue::Result<void>::success();
    }
    [[nodiscard]] cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        auto culling = a_builder.allow_pass_culling();
        if (!culling.has_value())
        {
            return culling;
        }
        return a_builder.write_attachment(m_output, {cue::FrameGraphLoad::Clear});
    }
    [[nodiscard]] cue::Result<void> execute(cue::FrameGraphContext &a_context) override
    {
        const auto &native = static_cast<const cue::dx12::DX12FrameGraphContext &>(a_context);
        std::printf("ProduceColorPass native=%d\n", native.native_render_pass_active());
        if (m_isUnused || a_context.clear_render_target(m_output, {0.0f, 0.0f, 0.0f, 1.0f}).has_value())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "ProduceColorPass.unexpected_clear"});
        }
        // 読み戻す色は Load の Clear だけで書き込み、Pass 本体では再 Clear しない
        return a_context.set_render_target(m_output);
    }

  private:
    cue::FrameGraphResourceHandle m_output;
    bool m_isUnused = false;
};

/// @brief 読み戻し用に Back Buffer の State を遷移させる
void transition(ID3D12GraphicsCommandList &a_list, ID3D12Resource &a_resource, D3D12_RESOURCE_STATES a_before,
                D3D12_RESOURCE_STATES a_after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = &a_resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = a_before;
    barrier.Transition.StateAfter = a_after;
    a_list.ResourceBarrier(1, &barrier);
}

/// @brief 多数の同 Queue Pass の提出集約を GPU Queue 上で検証する
class BatchTestPass final : public cue::FrameGraphPass
{
  public:
    /// @brief 実行回数と Queue を保持する
    BatchTestPass(int &a_count, cue::QueueType a_type) noexcept : m_count(&a_count), m_type(a_type)
    {
    }
    /// @brief Capture で提出範囲を識別する
    [[nodiscard]] const char *name() const noexcept override
    {
        return "BatchTest";
    }
    /// @brief 記録 Queue を固定する
    [[nodiscard]] cue::QueueType type() const noexcept override
    {
        return m_type;
    }
    /// @brief 固有 Resource を生成しない
    [[nodiscard]] cue::Result<void> setup(cue::FrameGraphBuilder &) override
    {
        return cue::Result<void>::success();
    }
    /// @brief Queue 間 Resource 依存を持たない
    [[nodiscard]] cue::Result<void> describe_resources(cue::FrameGraphBuilder &) override
    {
        return cue::Result<void>::success();
    }
    /// @brief 全 Pass の Callback が呼ばれたことを数える
    [[nodiscard]] cue::Result<void> execute(cue::FrameGraphContext &) override
    {
        ++*m_count;
        return cue::Result<void>::success();
    }

  private:
    int *m_count = nullptr;
    cue::QueueType m_type = cue::QueueType::Compute;
};

/// @brief 固定 Pass の State 計画と WARP の Back Buffer 画素を確認する
int run_tests(cue::dx12::AdapterSelection a_adapter)
{
    auto systemResult = cue::create_windows_window_system();
    if (!systemResult.has_value())
    {
        return 1;
    }
    auto system = systemResult.take_value();
    auto windowResult = system->create_window({"CueEngine Main Graph Test", {64, 64}});
    if (!windowResult.has_value())
    {
        return 2;
    }
    auto window = windowResult.take_value();
    if (!window->show().has_value())
    {
        return 3;
    }
    auto handleResult = cue::borrow_windows_window_handle(*window);
    auto deviceResult = cue::dx12::DX12RenderDevice::create(a_adapter);
    if (!handleResult.has_value() || !deviceResult.has_value())
    {
        return 4;
    }
    auto device = deviceResult.take_value();
    const auto info = device->query_info();
    if (info.has_value())
    {
        std::printf("Adapter=%s RenderPassTier=%u\n", info.try_value()->adapterName.c_str(),
                    info.try_value()->renderPassTier.value_or(UINT32_MAX));
    }
    auto rtvResult = cue::dx12::DX12DescriptorAllocator::create(*device->device(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8);
    auto srvResult =
        cue::dx12::DX12DescriptorAllocator::create(*device->device(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, true);
    auto queueResult = cue::dx12::DX12GpuCommandQueue::create(*device->device(), cue::QueueType::Graphics, 0);
    if (!rtvResult.has_value() || !srvResult.has_value() || !queueResult.has_value())
    {
        return 5;
    }
    auto rtvAllocator = rtvResult.take_value();
    auto srvAllocator = srvResult.take_value();
    auto viewsResult = cue::dx12::DX12ViewManager::create(*device, *rtvAllocator, *srvAllocator);
    if (!viewsResult.has_value())
    {
        return 31;
    }
    auto views = viewsResult.take_value();
    auto pipelinesResult = cue::dx12::DX12PipelineManager::create(*device);
    if (!pipelinesResult.has_value())
    {
        return 90;
    }
    auto pipelines = pipelinesResult.take_value();
    const cue::dx12::DX12ResourceContext resources{*device, *views, *pipelines};
    cue::queueLease queue(queueResult.take_value().release(), [](cue::IQueueContext *a_queue) { delete a_queue; });
    const cue::dx12::DX12SwapChainConfig config{64, 64, 2, DXGI_FORMAT_R8G8B8A8_UNORM, false, false};
    auto swapResult = cue::dx12::DX12SwapChain::create(resources, std::move(queue), *handleResult.try_value(), config);
    if (!swapResult.has_value())
    {
        return 6;
    }
    auto swapChain = swapResult.take_value();
    const std::array<float, 4> clearColor{0.2f, 0.4f, 0.6f, 1.0f};
    auto graphResult = cue::dx12::DX12MainFrameGraph::create(resources, *swapChain, {2, clearColor, {}});
    if (!graphResult.has_value())
    {
        return 7;
    }
    auto graph = graphResult.take_value();
    const auto &plan = graph->plan();
    if (plan.passes().size() != 2 || plan.passes()[0].name != "ClearFinalColor" ||
        plan.passes()[1].name != "PresentToSwapChain" || plan.passes()[0].barriersBefore.size() != 1 ||
        plan.passes()[0].barriersBefore[0].after != cue::FrameGraphResourceState::RenderTarget ||
        plan.passes()[1].barriersBefore.size() != 2 ||
        plan.passes()[1].barriersBefore[0].after != cue::FrameGraphResourceState::ShaderRead ||
        plan.passes()[1].barriersBefore[1].before != cue::FrameGraphResourceState::Present ||
        plan.passes()[1].barriersBefore[1].after != cue::FrameGraphResourceState::RenderTarget ||
        plan.passes()[1].barriersAfter.size() != 1 ||
        plan.passes()[1].barriersAfter[0].after != cue::FrameGraphResourceState::Common ||
        plan.final_barriers().size() != 1 || plan.final_barriers()[0].after != cue::FrameGraphResourceState::Present)
    {
        return 8;
    }
    const auto backIndex = swapChain->current_index();
    auto *backBuffer = swapChain->back_buffer(backIndex);
    if (!backBuffer || !swapChain->graphics_queue())
    {
        return 9;
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 totalBytes = 0;
    const auto backDesc = backBuffer->GetDesc();
    device->device()->GetCopyableFootprints(&backDesc, 0, 1, 0, &layout, nullptr, nullptr, &totalBytes);
    auto readbackResult =
        cue::dx12::DX12GpuResource::create_buffer(*device->device(), {totalBytes, cue::GpuMemoryUsage::Readback});
    auto commandPoolResult = cue::dx12::DX12CommandPool::create(*device);
    if (!readbackResult.has_value() || !commandPoolResult.has_value())
    {
        return 10;
    }
    auto readback = readbackResult.take_value();
    auto commandPool = commandPoolResult.take_value();
    auto commandResult = commandPool->acquire(cue::QueueType::Graphics);
    if (!commandResult.has_value())
    {
        return 11;
    }
    auto command = commandResult.take_value();
    auto *context = dynamic_cast<cue::dx12::DX12GpuCommandContext *>(command.get());
    if (!context || !context->command_list() || graph->record(2, *context).has_value() ||
        !graph->record(0, *context).has_value())
    {
        return 12;
    }
    auto *list = context->command_list();
    transition(*list, *backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = backBuffer;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = readback->resource();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = layout;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    transition(*list, *backBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    if (!command->close().has_value())
    {
        return 13;
    }
    auto submitResult = commandPool->submit(*swapChain->graphics_queue(), *command);
    if (!submitResult.has_value())
    {
        return 14;
    }
    std::shared_ptr<cue::ICommandCompletion> completion(submitResult.take_value());
    if (!graph->mark_submitted(0, completion).has_value() || !completion->wait().has_value())
    {
        return 15;
    }
    std::vector<std::byte> pixels(static_cast<std::size_t>(totalBytes));
    if (!readback->read(0, pixels).has_value())
    {
        return 16;
    }
    const auto matches = [&pixels, &layout](std::size_t a_x, std::size_t a_y)
    {
        const auto offset = a_y * layout.Footprint.RowPitch + a_x * 4;
        return std::to_integer<int>(pixels[offset]) == 51 && std::to_integer<int>(pixels[offset + 1]) == 102 &&
               std::to_integer<int>(pixels[offset + 2]) == 153 && std::to_integer<int>(pixels[offset + 3]) == 255;
    };
    if (!matches(0, 0) || !matches(63, 0) || !matches(0, 63) || !matches(63, 63) || !swapChain->present().has_value())
    {
        return 17;
    }
    command.reset();
    if (!graph->shutdown().has_value() || !graph->shutdown().has_value())
    {
        return 18;
    }
    auto poolResult = cue::dx12::DX12GpuResourcePool::create(*device);
    auto queuePoolResult = cue::dx12::DX12QueuePool::create(*device);
    if (!poolResult.has_value() || !queuePoolResult.has_value())
    {
        return 19;
    }
    auto pool = poolResult.take_value();
    auto queuePool = queuePoolResult.take_value();
    // 一つの Upload 領域に頂点・Index・間接引数を用意し、最後の GPU 完了まで保持する
    const MeshTestData meshData;
    auto meshBuffer = cue::dx12::DX12GpuResource::create_buffer(
        *device->device(), {sizeof(meshData), cue::GpuMemoryUsage::Upload});
    if (!meshBuffer.has_value())
    {
        return 95;
    }
    auto upload = meshBuffer.take_value();
    if (!upload->write(0, std::as_bytes(std::span(&meshData, 1))).has_value())
    {
        return 95;
    }
    auto poolBufferResult = pool->create_buffer({64});
    cue::GpuTexture2DDesc poolTextureDesc{64, 64};
    poolTextureDesc.isRenderTarget = true;
    poolTextureDesc.isShaderReadable = true;
    poolTextureDesc.clearColor = {0.1f, 0.2f, 0.3f, 1.0f};
    auto poolTextureResult = pool->create_texture2d(poolTextureDesc);
    if (!poolBufferResult.has_value() || !poolTextureResult.has_value())
    {
        return 19;
    }
    const auto poolBuffer = poolBufferResult.take_value();
    const auto poolTexture = poolTextureResult.take_value();
    int customCallCount = 0;
    bool customEnabled = true;
    int poolCallCount = 0;
    int computeCallCount = 0;
    auto extendedResult = cue::dx12::DX12MainFrameGraph::create(
        resources, *swapChain,
        {2, clearColor,
         [&customCallCount, &customEnabled, &poolCallCount, &computeCallCount, &pool, poolBuffer,
          poolTexture, &upload](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle a_finalColor) -> cue::Result<void>
         {
             auto testResult =
                 a_graph.add_pass(std::make_unique<TestPass>(a_finalColor, customCallCount, customEnabled));
             if (!testResult.has_value())
             {
                 return testResult;
             }
             auto unused = a_graph.add_pass(std::make_unique<ProduceColorPass>(true));
             if (!unused.has_value())
             {
                 return unused;
             }
             auto produceResult = a_graph.add_pass(std::make_unique<ProduceColorPass>());
             if (!produceResult.has_value())
             {
                 return produceResult;
             }
             auto consumeResult = a_graph.export_texture2d("PassAOutput", "FinalColorTexture", cue::QueueType::Copy);
             if (!consumeResult.has_value())
             {
                 return consumeResult;
             }
             auto poolResult = a_graph.add_pass(std::make_unique<PoolPass>(*pool, poolBuffer, poolCallCount));
             if (!poolResult.has_value())
             {
                 return poolResult;
             }
             auto poolTextureWriteResult = a_graph.add_pass(std::make_unique<PoolTexturePass>(*pool, poolTexture));
             if (!poolTextureWriteResult.has_value())
             {
                 return poolTextureWriteResult;
             }
             auto poolTextureReadResult = a_graph.add_pass(std::make_unique<PoolTextureReadPass>());
             if (!poolTextureReadResult.has_value())
             {
                 return poolTextureReadResult;
             }
             auto copied = a_graph.add_pass(std::make_unique<MeshUploadPass>(*upload));
             if (!copied.has_value())
             {
                 return copied;
             }
             auto mesh = a_graph.add_pass(std::make_unique<MeshCommandPass>(*upload, a_finalColor));
             if (!mesh.has_value())
             {
                 return mesh;
             }
             return a_graph.add_pass(std::make_unique<ComputePass>(computeCallCount, a_finalColor));
         }});
    if (!extendedResult.has_value())
    {
        return 19;
    }
    auto extended = extendedResult.take_value();
    if (extended->plan().declared_pass_count() != 12 || extended->plan().passes().size() != 11 ||
        extended->plan().passes()[0].name != "ClearFinalColor" ||
        extended->plan().passes()[1].name != "AfterClear" || extended->plan().passes()[2].name != "ProduceColor" ||
        extended->plan().passes()[3].name != "Export.FinalColorTexture" ||
        extended->plan().passes()[4].name != "PoolRead" ||
        extended->plan().passes()[5].name != "PoolTextureWrite" ||
        extended->plan().passes()[6].name != "PoolTextureRead" || extended->plan().passes()[7].name != "MeshUpload" ||
        extended->plan().passes()[8].name != "MeshCommands" || extended->plan().passes()[9].name != "Compute" ||
        extended->plan().passes()[10].name != "PresentToSwapChain" ||
        extended->plan().passes()[2].barriersAfter.size() != 1 ||
        extended->plan().passes()[2].barriersAfter[0].after != cue::FrameGraphResourceState::Common ||
        extended->plan().passes()[3].barriersBefore[0].before != cue::FrameGraphResourceState::Common ||
        extended->plan().passes()[3].barriersAfter.size() != 2 ||
        extended->plan().passes()[3].barriersAfter[0].after != cue::FrameGraphResourceState::Common ||
        extended->plan().passes()[10].barriersBefore[0].before != cue::FrameGraphResourceState::NonPixelShaderRead)
    {
        return 20;
    }
    customEnabled = false;
    if (extended->execute(0, {*commandPool, *queuePool}).has_value() || customCallCount != 0 || poolCallCount != 0 ||
        computeCallCount != 0)
    {
        return 21;
    }
    customEnabled = true;
    const auto initialDiagnostics = cue::gpu_diagnostics().size();
    cue::TimingTraceFrame diagnosticFrame(32);
    auto executeResult = extended->execute(0, {*commandPool, *queuePool});
    if (!executeResult.has_value() || !*executeResult.try_value() || customCallCount != 1 || poolCallCount != 1 ||
        computeCallCount != 1)
    {
        return 22;
    }
    auto *extendedBackBuffer = swapChain->back_buffer(swapChain->current_index());
    auto verifyCommandResult = commandPool->acquire(cue::QueueType::Graphics);
    if (!extendedBackBuffer || !verifyCommandResult.has_value())
    {
        return 24;
    }
    auto verifyCommand = verifyCommandResult.take_value();
    auto *verifyContext = dynamic_cast<cue::dx12::DX12GpuCommandContext *>(verifyCommand.get());
    if (!verifyContext || !verifyContext->command_list())
    {
        return 25;
    }
    auto *verifyList = verifyContext->command_list();
    transition(*verifyList, *extendedBackBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    source.pResource = extendedBackBuffer;
    verifyList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    transition(*verifyList, *extendedBackBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    if (!verifyCommand->close().has_value())
    {
        return 26;
    }
    auto verifySubmitResult = commandPool->submit(*swapChain->graphics_queue(), *verifyCommand);
    if (!verifySubmitResult.has_value())
    {
        return 27;
    }
    auto verifyCompletion = verifySubmitResult.take_value();
    if (!verifyCompletion->wait().has_value() || !readback->read(0, pixels).has_value())
    {
        return 28;
    }
    const auto outputMatches = [&pixels, &layout](std::size_t a_x, std::size_t a_y)
    {
        const auto offset = a_y * layout.Footprint.RowPitch + a_x * 4;
        const auto red = std::to_integer<int>(pixels[offset]);
        const auto green = std::to_integer<int>(pixels[offset + 1]);
        const auto blue = std::to_integer<int>(pixels[offset + 2]);
        return red >= 203 && red <= 205 && green >= 25 && green <= 27 && blue >= 76 && blue <= 78 &&
               std::to_integer<int>(pixels[offset + 3]) == 255;
    };
    // 背景は維持され、左の直接描画と右の間接描画の両方が緑になる
    const auto green = [&](std::size_t a_x)
    {
        const auto offset = 32 * layout.Footprint.RowPitch + a_x * 4;
        return pixels[offset] == std::byte{} && pixels[offset + 1] == std::byte{255} &&
               pixels[offset + 2] == std::byte{} && pixels[offset + 3] == std::byte{255};
    };
    if (!outputMatches(0, 0) || !outputMatches(63, 63) || !green(16) || !green(48))
    {
        return 29;
    }
    // 元の Graph の Descriptor を回収し、同じ小容量 Fixture を Stress Graph に再利用する
    if (cue::gpu_diagnostics().size() != initialDiagnostics || !extended->shutdown().has_value())
        return 66;
    // GPU 完了の回収時にだけ記録され、16 件を超えた分は一つの欠落通知になる
    const auto diagnostics = cue::gpu_diagnostics();
    if (diagnostics.size() != initialDiagnostics + 17 || diagnostics[initialDiagnostics].code != 100 ||
        diagnostics[initialDiagnostics].values != std::array<std::uint32_t, 3>{11, 22, 33} ||
        !diagnostics[initialDiagnostics + 1].isAssertion || diagnostics[initialDiagnostics + 1].code != 101 ||
        diagnostics.back().dropped != 3 || diagnostics.back().pass != 9 ||
        std::strcmp(diagnostics.back().passName.data(), "Compute") != 0 ||
        (cue::timing_trace_frame() != cue::k_unknownTimingFrame && diagnostics.back().frame != 33))
    {
        return 94;
    }
    // 32 Context を超える 96 Compute Pass を一つの提出へまとめ、各 Frame の Signal を一回にする
    int batchCalls = 0;
    auto stressResult = cue::dx12::DX12MainFrameGraph::create(
        resources, *swapChain,
        {2, clearColor, [&batchCalls](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle) -> cue::Result<void>
         {
             for (int index = 0; index < 96; ++index)
             {
                 auto added = a_graph.add_pass(std::make_unique<BatchTestPass>(batchCalls, cue::QueueType::Compute));
                 if (!added.has_value())
                     return added;
             }
             return cue::Result<void>::success();
         }});
    if (!stressResult.has_value())
    {
        std::fprintf(stderr, "Stress graph create: %s (%lld)\n", stressResult.try_error()->operation.c_str(),
                     static_cast<long long>(stressResult.try_error()->nativeCode));
        return 60;
    }
    GpuTraceVerifier gpuTrace;
    auto stress = stressResult.take_value();
    auto computeQueueResult = queuePool->acquire(cue::QueueType::Compute);
    if (!computeQueueResult.has_value())
        return 61;
    auto computeQueue = computeQueueResult.take_value();
    const auto fenceBefore = computeQueue->latest_fence_value();
    computeQueue.reset();
    for (int frame = 0; frame < 2; ++frame)
    {
        cue::TimingTraceFrame logicalFrame(100 + frame);
        auto executed = stress->execute(0, {*commandPool, *queuePool});
        if (!executed.has_value() || !*executed.try_value())
            return 62;
    }
    computeQueueResult = queuePool->acquire(cue::QueueType::Compute);
    if (!computeQueueResult.has_value())
        return 63;
    computeQueue = computeQueueResult.take_value();
    if (computeQueue->latest_fence_value() != fenceBefore + 2 || batchCalls != 192)
        return 64;
    computeQueue.reset();
    const auto measured = stress->performance();
    if (measured.record.sampleCount != 2 || measured.frameWait.sampleCount != 2 || measured.completedGpuFrames != 1 ||
        measured.frameBlocked.totalSampleCount > 1 || measured.frameWait.totalDuration != measured.frameBlocked.totalDuration ||
        measured.gpuPasses.size() != 98 || !measured.gpuPasses.front().isAvailable ||
        !measured.gpuPasses[1].isAvailable || measured.gpuPasses[1].queue != cue::QueueType::Compute ||
        !stress->shutdown().has_value())
    {
        return 65;
    }
#if defined(CUE_ENABLE_TIMING_TRACE)
    if (gpuTrace.count != 196)
    {
        return 66;
    }
    for (std::size_t index = 0; index < gpuTrace.count; ++index)
    {
        const auto &sample = gpuTrace.samples[index];
        if (sample.frame != (index < 98 ? 100u : 101u) || sample.queue == 0 || sample.frequency == 0 ||
            sample.endTick < sample.beginTick || sample.status != 0)
        {
            return 67;
        }
    }
#endif
    verifyCommand.reset();
    if (!extended->shutdown().has_value() || !commandPool->shutdown().has_value() ||
        !queuePool->shutdown().has_value() || !pool->retire(poolBuffer).has_value() || !pool->shutdown().has_value() ||
        !swapChain->shutdown().has_value() || !window->destroy().has_value())
    {
        return 23;
    }
    return 0;
}

/// @brief FinalColor の全画面表示を新しい寸法の四隅から読み戻し、Viewport の更新も検証する
bool check_resized_pixels(cue::dx12::DX12RenderDevice &a_device, cue::dx12::DX12MainFrameGraph &a_graph,
                          cue::dx12::DX12SwapChain &a_swapChain, cue::dx12::DX12CommandPool &a_commandPool,
                          std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_frameIndex,
                          bool a_expectsBars = false,
                          const std::function<bool(std::span<const std::byte>, unsigned)> &a_verify = {},
                          const std::function<bool()> &a_afterRecord = {})
{
    auto *backBuffer = a_swapChain.back_buffer(a_swapChain.current_index());
    if (!backBuffer || !a_swapChain.graphics_queue())
    {
        return false;
    }
    const auto desc = backBuffer->GetDesc();
    if (desc.Width != a_width || desc.Height != a_height)
    {
        return false;
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 totalBytes = 0;
    a_device.device()->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &totalBytes);
    auto readbackResult =
        cue::dx12::DX12GpuResource::create_buffer(*a_device.device(), {totalBytes, cue::GpuMemoryUsage::Readback});
    auto commandResult = a_commandPool.acquire(cue::QueueType::Graphics);
    if (!readbackResult.has_value() || !commandResult.has_value())
    {
        return false;
    }
    auto readback = readbackResult.take_value();
    auto command = commandResult.take_value();
    auto *context = dynamic_cast<cue::dx12::DX12GpuCommandContext *>(command.get());
    if (!context || !context->command_list() || !a_graph.record(a_frameIndex, *context).has_value())
    {
        return false;
    }
    if (a_afterRecord && !a_afterRecord())
    {
        a_graph.discard_unsubmitted(a_frameIndex);
        return false;
    }
    auto *list = context->command_list();
    // Graph が Present へ戻した BackBuffer を CopySource として借用し、読み戻し後に同じ State へ戻す
    transition(*list, *backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = backBuffer;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = readback->resource();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = layout;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    transition(*list, *backBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    if (!command->close().has_value())
    {
        a_graph.discard_unsubmitted(a_frameIndex);
        return false;
    }
    auto submitted = a_commandPool.submit(*a_swapChain.graphics_queue(), *command);
    if (!submitted.has_value())
    {
        a_graph.discard_unsubmitted(a_frameIndex);
        return false;
    }
    std::shared_ptr<cue::ICommandCompletion> completion(submitted.take_value());
    if (!a_graph.mark_submitted(a_frameIndex, completion).has_value() || !completion->wait().has_value())
    {
        return false;
    }
    std::vector<std::byte> pixels(static_cast<std::size_t>(totalBytes));
    if (!readback->read(0, pixels).has_value())
    {
        return false;
    }
    const auto matches = [&pixels, &layout](std::uint32_t a_x, std::uint32_t a_y)
    {
        const auto offset = static_cast<std::size_t>(a_y) * layout.Footprint.RowPitch + a_x * 4;
        return std::to_integer<int>(pixels[offset]) == 51 && std::to_integer<int>(pixels[offset + 1]) == 102 &&
               std::to_integer<int>(pixels[offset + 2]) == 153 && std::to_integer<int>(pixels[offset + 3]) == 255;
    };
    if (a_verify)
    {
        command.reset();
        return a_verify(pixels, layout.Footprint.RowPitch) && a_swapChain.present().has_value();
    }
    // 四隅を検証することで、旧寸法の Viewport／Scissor が残る不具合も検出する
    const auto black = [&](std::size_t a_x)
    {
        return pixels[4 * a_x] == std::byte{} && pixels[4 * a_x + 1] == std::byte{} &&
               pixels[4 * a_x + 2] == std::byte{} && pixels[4 * a_x + 3] == std::byte{255};
    };
    const bool valid = a_expectsBars
        ? black(0) && black(19) && matches(20, 0) && matches(139, 89) && black(140) && black(159)
        : matches(0, 0) && matches(a_width - 1, 0) && matches(0, a_height - 1) && matches(a_width - 1, a_height - 1);
    command.reset();
    return valid && a_swapChain.present().has_value();
}

/// @brief 全 Graph 所有者の停止後に Descriptor Slot が残らないことを検証する
bool check_free_descriptors(cue::dx12::DX12DescriptorAllocator &a_allocator, std::uint32_t a_capacity)
{
    std::vector<cue::dx12::DX12DescriptorHandle> handles;
    bool valid = true;
    for (std::uint32_t index = 0; index < a_capacity; ++index)
    {
        auto result = a_allocator.allocate();
        if (!result.has_value())
        {
            valid = false;
            break;
        }
        handles.push_back(result.take_value());
    }
    valid = valid && !a_allocator.allocate().has_value();
    for (const auto handle : handles)
    {
        valid = a_allocator.release(handle).has_value() && valid;
    }
    return valid;
}

/// @brief Resize 中の重大診断と、全 Owner 破棄後に残る GPU Object を検出する
bool check_resize_messages(ID3D12InfoQueue &a_queue, bool a_checkLeaks)
{
    bool valid = true;
    for (UINT64 index = 0; index < a_queue.GetNumStoredMessagesAllowedByRetrievalFilter(); ++index)
    {
        SIZE_T size = 0;
        if (FAILED(a_queue.GetMessage(index, nullptr, &size)))
        {
            return false;
        }
        std::vector<std::byte> storage(size);
        auto *message = reinterpret_cast<D3D12_MESSAGE *>(storage.data());
        if (FAILED(a_queue.GetMessage(index, message, &size)))
        {
            return false;
        }
        const bool leak = a_checkLeaks && std::strstr(message->pDescription, "Live ID3D12") &&
                          !std::strstr(message->pDescription, "Live ID3D12Device ");
        if (leak || message->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
            message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)
        {
            std::fprintf(stderr, "%s\n", message->pDescription);
            valid = false;
        }
    }
    return valid;
}

/// @brief 機能停止後は新しい Pass で再構築し、使い切りの Pass と重大な失敗では再試行しない
[[nodiscard]] bool check_setup_recovery(const cue::dx12::DX12ResourceContext &a_resources,
                                        cue::dx12::DX12SwapChain &a_swapChain)
{
    int configured = 0;
    int recovered = 0;
    int factoryCalls = 0;
    int executed = 0;
    bool enabled = true;
    HRESULT failure = DXGI_ERROR_UNSUPPORTED;
    const auto makeConfig = [&]()
    {
        cue::dx12::DX12MainFrameGraphConfig config;
        config.configure = [&](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle a_color)
        {
            ++configured;
            return a_graph.add_pass(std::make_unique<TestPass>(a_color, executed, enabled, failure));
        };
        config.displayPassFactory = [&]()
        {
            ++factoryCalls;
            return std::make_unique<cue::PresentToSwapChainPass>();
        };
        config.recoverBuild = [&](const cue::Error &a_error)
        {
            ++recovered;
            if (a_error.operation != "TestPass.setup" || a_error.nativeCode != failure)
            {
                return false;
            }
            failure = S_OK;
            return true;
        };
        return config;
    };

    auto created = cue::dx12::DX12MainFrameGraph::create(a_resources, a_swapChain, makeConfig());
    if (!created.has_value() || configured != 2 || recovered != 1 || factoryCalls != 2)
    {
        return false;
    }
    auto graph = created.take_value();
    failure = E_INVALIDARG;
    if (!graph->resize(a_resources, 96, 64).has_value() || configured != 4 || recovered != 2 || factoryCalls != 4 ||
        !graph->shutdown().has_value())
    {
        return false;
    }
    graph.reset();

    for (const auto code : {DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_RESET, E_OUTOFMEMORY, DXGI_ERROR_UNSUPPORTED})
    {
        failure = code;
        auto config = makeConfig();
        if (code == DXGI_ERROR_UNSUPPORTED)
        {
            // Factory を併記しても最初の表示 Pass の所有権は復元できない
            config.displayPass = std::make_unique<cue::PresentToSwapChainPass>();
        }
        auto rejected = cue::dx12::DX12MainFrameGraph::create(a_resources, a_swapChain, std::move(config));
        if (rejected.has_value() || rejected.try_error()->nativeCode != code || recovered != 2)
        {
            return false;
        }
    }

    // 停止すべき機能を実際には停止しない Callback でも無限に再試行しない
    configured = 0;
    recovered = 0;
    auto config = makeConfig();
    config.recoverBuild = [&](const cue::Error &)
    {
        ++recovered;
        return true;
    };
    auto repeated = cue::dx12::DX12MainFrameGraph::create(a_resources, a_swapChain, std::move(config));
    return !repeated.has_value() && repeated.try_error()->nativeCode == DXGI_ERROR_UNSUPPORTED &&
           configured == 4 && recovered == 3;
}

/// @brief 文字の内部に 2×2 複製でない画素があり、表示端と入力の半開区間が一致することを確認する
bool check_ui_pixels(std::span<const std::byte> a_pixels, unsigned a_pitch, cue::DisplayRect a_view,
                     const cue::GameUiWidget &a_widget, std::span<const std::uint32_t> a_reference)
{
    const auto rgb = [&](unsigned a_x, unsigned a_y)
    {
        const auto offset = (a_view.y + a_y) * a_pitch + (a_view.x + a_x) * 4;
        return (std::to_integer<unsigned>(a_pixels[offset]) << 16) |
               (std::to_integer<unsigned>(a_pixels[offset + 1]) << 8) | std::to_integer<unsigned>(a_pixels[offset + 2]);
    };
    const auto inside = [&](unsigned a_x, unsigned a_y)
    {
        const auto pointer =
            cue::game_pointer(float(a_view.x + a_x), float(a_view.y + a_y),
                              {float(a_view.x), float(a_view.y), float(a_view.width), float(a_view.height)});
        return pointer && cue::hit_game_ui_button(a_widget, (*pointer)[0], (*pointer)[1]);
    };
    unsigned varied = 0;
    unsigned ink = 0;
    // 同じ正規化座標を使う各解像度で、ボタンの外側も含めて照合する
    for (unsigned y = a_view.height / 3; y < a_view.height / 2; ++y)
    {
        for (unsigned x = 0; x < a_view.width / 4; ++x)
        {
            const auto value = rgb(x, y);
            const auto expected = a_reference[y * a_view.width + x] & 0xffffffu;
            if (inside(x, y) != (expected != 0) || value != (expected ? expected : 0x336699u))
            {
                std::fprintf(stderr, "UI mismatch %u,%u rgb %06x reference %06x\n", x, y, value, expected);
                return false;
            }
            if ((value >> 16) > 128)
            {
                ++ink;
            }
            if (x % 2 == 0 && y % 2 == 0 && inside(x, y) && inside(x + 1, y + 1) &&
                (value != rgb(x + 1, y) || value != rgb(x, y + 1) || value != rgb(x + 1, y + 1)))
            {
                ++varied;
            }
        }
    }
    std::printf("UI %ux%u ink=%u nonuniform=%u bitmapBytes=%zu\n", a_view.width, a_view.height, ink, varied,
                a_reference.size_bytes());
    return ink > 50 && varied > 30 && (!a_view.x || a_pixels[a_pitch * (a_view.height / 2)] == std::byte{}) &&
           (!a_view.y || a_pixels[0] == std::byte{});
}

/// @brief 720p で全角 16 文字の最後まで表示でき、短い枠の外へ書き込まないことを確認する
bool check_ui_text(cue::dx12::GameUiText &a_text)
{
    const auto canvas = cue::dx12::game_ui_canvas(1280, 720);
    const auto preview = cue::dx12::game_ui_canvas(1920, 1080, 4.0 / 3);
    if (preview.fontWidth64 <= preview.fontHeight64 || !a_text.set_pixel_size(canvas.fontWidth64, canvas.fontHeight64))
    {
        return false;
    }
    const std::array widgets{
        cue::GameUiWidget{cue::GameUiKind::Label, {0, 0, 336.0f / 960, 0.1f}, "田田田田田田田田田田田田田田田田"}};
    std::vector<std::uint32_t> pixels;
    if (!cue::dx12::rasterize_game_ui(widgets, pixels, a_text, canvas).has_value())
    {
        return false;
    }
    // 15 文字分は正確に 400 画素。整数丸めを累積すると末尾で 5 画素ずれる
    unsigned ink = 0;
    for (int y = 0; y < 72; ++y)
    {
        for (int x = canvas.padding; x < canvas.padding + 26; ++x)
        {
            const auto index = y * canvas.width + x;
            if (pixels[index] != pixels[index + 400])
            {
                return false;
            }
            ink += (pixels[index] >> 16 & 255) > 128;
        }
    }
    // 旧パッケージ相当のフォントなしでも GDI で描画できることを確認する
    cue::dx12::GameUiText fallback;
    const std::array narrow{cue::GameUiWidget{cue::GameUiKind::Label, {0, 0, 0.1f, 0.1f}, "Long long long label"}};
    if (!ink || !cue::dx12::rasterize_game_ui(narrow, pixels, fallback, canvas).has_value())
    {
        return false;
    }
    for (unsigned y = 0; y < 72; ++y)
    {
        if (pixels[y * canvas.width + 128])
        {
            return false;
        }
    }
    return true;
}

/// @brief 選択枠・中空の照準・敵 3 体の追従マーカーを 3D メッシュなしで作る
std::vector<cue::GameUiShape> hud_shapes(float a_offset)
{
    using Kind = cue::GameUiShapeKind;
    std::vector<cue::GameUiShape> result{{Kind::Rect, {0.1f, 0.1f, 0.2f, 0.15f}, {1, 0, 0, 0.5f}, 0, 1},
                                         {Kind::Rect, {-0.1f, 0.1f, 0.3f, 0.15f}, {0, 0, 1, 1}},
                                         {Kind::Outline, {0.375f, 0.25f, 0.25f, 0.5f}, {1, 1, 1, 1}, 3}};
    for (const float x : {-1.0f, 1.0f})
    {
        for (const float y : {-1.0f, 1.0f})
        {
            const auto u = 0.5f + x * 0.05f, v = 0.5f + y * 0.1f;
            result.push_back({Kind::Line, {u, v, u - x * 0.02f, v}, {0, 1, 1, 1}, 3});
            result.push_back({Kind::Line, {u, v, u, v - y * 0.04f}, {0, 1, 1, 1}, 3});
            for (float center : {0.2f, 0.5f, 0.8f})
            {
                const float cx = center + a_offset;
                result.push_back({Kind::Line, {cx + x * 0.04f, 0.85f, cx, 0.85f + y * 0.06f}, {1, 1, 0, 1}, 4});
            }
        }
    }
    return result;
}

/// @brief 実際の BackBuffer で透明度、レイヤー、文字、角丸、進捗、移動前後の位置を調べる
bool check_hud_pixels(std::span<const std::byte> a_bytes, unsigned a_pitch, cue::DisplayRect a_view, float a_offset,
                      bool a_styled)
{
    const auto read = [&](float a_x, float a_y)
    {
        const auto i =
            (a_view.y + unsigned(a_y * a_view.height)) * a_pitch + (a_view.x + unsigned(a_x * a_view.width)) * 4;
        return std::array{std::to_integer<int>(a_bytes[i]), std::to_integer<int>(a_bytes[i + 1]),
                          std::to_integer<int>(a_bytes[i + 2])};
    };
    const auto matches = [&](float a_x, float a_y, std::array<int, 3> a_expected)
    {
        const auto pixel = read(a_x, a_y);
        for (unsigned i = 0; i < 3; ++i)
        {
            if (std::abs(pixel[i] - a_expected[i]) > 2)
            {
                std::fprintf(stderr, "HUD %u x %u (%f, %f) got %d %d %d\n", a_view.width, a_view.height, a_x, a_y,
                             pixel[0], pixel[1], pixel[2]);
                return false;
            }
        }
        return true;
    };
    const std::array clear{51, 102, 153};
    if (!matches(0.01f, 0.15f, {0, 0, 255}) || !matches(0.15f, 0.15f, {128, 0, 128}) ||
        !matches(0.25f, 0.15f, {153, 51, 76}) || !matches(0.376f, 0.5f, {255, 255, 255}) ||
        !matches(0.381f, 0.5f, clear) || !matches(0.5f, 0.5f, clear) || !matches(0.46f, 0.4f, {0, 255, 255}))
    {
        return false;
    }
    for (const float center : {0.2f, 0.5f, 0.8f})
    {
        if (!matches(center + a_offset + 0.02f, 0.82f, {255, 255, 0}) || !matches(center + a_offset, 0.85f, clear) ||
            (a_offset && !matches(center + 0.02f, 0.82f, clear)))
        {
            return false;
        }
    }
    if (!a_styled)
    {
        return matches(0.78f, 0.15f, clear);
    }
    if (!matches(0.78f, 0.15f, {255, 0, 0}) || !matches(0.9f, 0.15f, {0, 0, 0}) ||
        !matches(0.86f, 0.15f, a_offset ? std::array{255, 0, 0} : std::array{0, 0, 0}) ||
        !matches(0.701f, 0.101f, clear) || !matches(0.701f, 0.15f, {0, 0, 255}) ||
        !matches(0.15f, 0.35f, {70, 202, 167}))
    {
        return false;
    }
    // 半透明の黒に緑の日本語を重ねる。マスクの内外で文字色と背景色を別々に検証する
    if (!matches(0.39f, 0.1f, {25, 51, 76}))
    {
        return false;
    }
    for (unsigned y = a_view.height / 16; y < a_view.height / 7; ++y)
    {
        for (unsigned x = a_view.width * 2 / 5; x < a_view.width * 3 / 5; ++x)
        {
            if (read((x + 0.5f) / a_view.width, (y + 0.5f) / a_view.height)[1] > 230)
            {
                return true;
            }
        }
    }
    return false;
}

/// @brief 透明な中央と色の異なる四隅を持つ画像を、Scene と同じ SRV Table に登録する
bool prepare_ui_image(cue::dx12::SceneMaterialSet &a_set, ID3D12Device &a_device, cue::dx12::DX12CommandPool &a_pool,
                      cue::dx12::DX12SwapChain &a_swapChain)
{
    auto image = std::make_shared<cue::TextureResource>();
    image->assetId = "7d1041ee-7bca-4229-a260-a7e0fa4c1eac";
    image->data.width = image->data.height = 32;
    for (unsigned y = 0; y < 32; ++y)
    {
        for (unsigned x = 0; x < 32; ++x)
        {
            const bool side = x < 8 || x >= 24, end = y < 8 || y >= 24;
            const bool corner = side && end;
            const unsigned rgba[] = {!corner || x < 8, !corner || ((x < 8) != (y < 8)), !corner || (x >= 24 && y >= 24),
                                     side || end};
            for (const auto channel : rgba)
            {
                image->data.bytes.push_back(std::byte(channel * 255));
            }
        }
    }
    cue::dx12::DX12TexturePool textures;
    auto prepared = textures.prepare(a_device, {{image->assetId, image}}, true);
    auto acquired = a_pool.acquire(cue::QueueType::Graphics);
    if (!prepared.has_value() || !acquired.has_value())
    {
        return false;
    }
    auto command = acquired.take_value();
    auto *native = dynamic_cast<cue::dx12::DX12GpuCommandContext *>(command.get());
    if (!native || !native->command_list())
    {
        return false;
    }
    auto update = prepared.take_value();
    for (const auto &upload : update.uploads)
    {
        auto &resource = *upload.destination->resource.Get();
        transition(*native->command_list(), resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        upload.record(*native->command_list());
        transition(*native->command_list(), resource, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    if (!command->close().has_value())
    {
        return false;
    }
    auto submitted = a_pool.submit(*a_swapChain.graphics_queue(), *command);
    if (!submitted.has_value() || !(*submitted.try_value())->wait().has_value())
    {
        return false;
    }
    a_set.textures = update.table;
    auto &record = a_set.values.emplace_back();
    record.textureIndex = update.table->shader_index(update.table->find(image->assetId));
    record.textureExtent = 32 | (32 << 16);
    a_set.ids.emplace(image->assetId, 0);
    return record.textureIndex != 0;
}

/// @brief 論理画素で四隅・透明部分・回転中心・縮小・凹部を比較する
bool check_decoration_pixels(std::span<const std::byte> a_bytes, unsigned a_pitch, unsigned a_width, bool a_imageOnly)
{
    const auto matches = [&](float x, float y, std::array<int, 3> rgb)
    {
        const auto index = unsigned(y * a_width / 960) * a_pitch + unsigned(x * a_width / 960) * 4;
        for (unsigned i = 0; i < 3; ++i)
        {
            if (std::abs(std::to_integer<int>(a_bytes[index + i]) - rgb[i]) > 3)
            {
                std::fprintf(stderr, "UI %u (%g,%g) channel %u expected %d got %d\n", a_width, x, y, i, rgb[i],
                             std::to_integer<int>(a_bytes[index + i]));
                return false;
            }
        }
        return true;
    };
    const std::array clear{51, 102, 153};
    // 240×135 と 12×10 のパネル。小さい方は 8+8 の縁を 6+6 と 5+5 に縮める
    if (!matches(100, 58, {255, 0, 0}) || !matches(332, 58, {0, 255, 0}) || !matches(100, 185, {255, 255, 0}) ||
        !matches(332, 185, {0, 0, 255}) || !matches(108, 58, {255, 255, 255}) || !matches(200, 100, clear) ||
        !matches(435, 56, {255, 0, 0}) || !matches(441, 62, {0, 0, 255}))
    {
        return false;
    }
    // 上辺を横切って背景への抜けを検出する
    for (unsigned x = 98; x < 334; ++x)
    {
        const auto i = unsigned(57.0f * a_width / 960) * a_pitch + unsigned(float(x) * a_width / 960) * 4;
        if (std::to_integer<int>(a_bytes[i]) + std::to_integer<int>(a_bytes[i + 1]) < 250)
        {
            return false;
        }
    }
    if (a_imageOnly)
    {
        return matches(660, 66, clear) && matches(192, 324, clear);
    }
    // 90 度回転した左上の半透明赤と背面の青、前景の白、画面外から入る画像の右上
    return matches(660, 66, {64, 0, 128}) && matches(620, 104, {0, 0, 255}) && matches(600, 99, {255, 255, 255}) &&
           matches(12, 66, {0, 255, 0}) && matches(192, 324, {153, 51, 76}) && matches(280, 375, clear) &&
           matches(480, 324, clear) && matches(528, 351, {0, 255, 255});
}

/// @brief 前回の二枠を使い回し、同じ字形の並べ替え、追加、退避後の再利用を CPU の結果と照合する
bool check_ui_atlas(cue::dx12::DX12RenderDevice &a_device, cue::dx12::DX12MainFrameGraph &a_graph,
                    cue::dx12::DX12SwapChain &a_swapChain, cue::dx12::DX12CommandPool &a_pool,
                    std::vector<cue::GameUiWidget> &a_widgets, cue::dx12::GameUiText &a_text,
                    const cue::dx12::GameUiCanvas &a_canvas)
{
    std::vector<std::uint32_t> reference;
    const auto compare = [&](std::span<const std::byte> a_pixels, unsigned a_pitch)
    {
        for (unsigned y = 0; y < a_canvas.height; ++y)
        {
            for (unsigned x = 0; x < a_canvas.width; ++x)
            {
                const auto offset = y * a_pitch + 4 * x;
                const auto rgb = (std::to_integer<unsigned>(a_pixels[offset]) << 16) |
                                 (std::to_integer<unsigned>(a_pixels[offset + 1]) << 8) |
                                 std::to_integer<unsigned>(a_pixels[offset + 2]);
                const auto expected = reference[y * a_canvas.width + x] & 0xffffffu;
                if (rgb != (expected ? expected : 0x336699u))
                {
                    std::fprintf(stderr, "Atlas mismatch at %u,%u: %06x vs %06x\n", x, y, rgb, expected);
                    return false;
                }
            }
        }
        return true;
    };
    const auto render = [&](unsigned a_slot, std::size_t a_min, std::size_t a_max)
    {
        if (!cue::dx12::rasterize_game_ui(a_widgets, reference, a_text, a_canvas).has_value())
        {
            return false;
        }
#if defined(CUE_ENABLE_TRACYX)
        const auto before = cue::traced_upload_bytes();
#else
        (void)a_min;
        (void)a_max;
#endif
        if (!check_resized_pixels(a_device, a_graph, a_swapChain, a_pool, a_canvas.width, a_canvas.height, a_slot,
                                  false, compare))
        {
            return false;
        }
#if defined(CUE_ENABLE_TRACYX)
        const auto written = cue::traced_upload_bytes() - before;
        std::printf("Atlas slot=%u uploadBytes=%llu\n", a_slot, static_cast<unsigned long long>(written));
        return written >= a_min && written <= a_max;
#else
        return true;
#endif
    };
    const auto saved = a_widgets;
    a_widgets[0].text = "開始作戦";
    if (!render(1, 1, 1024))
    {
        return false;
    }
    // 未登録の数字だけが追加される。別枠も追いついた後は転送しない
    a_widgets[0].text = "開始作0";
    if (!render(0, 1025, 8192) || !render(1, 1025, 8192) || !render(0, 0, 0))
    {
        return false;
    }
    // 4K の異なる漢字で 1 MiB を超過させ、画面全体を従来経路へ退避する
    a_widgets.clear();
    for (unsigned row = 0; row < 16; ++row)
    {
        std::wstring label;
        for (unsigned col = 0; col < 42; ++col)
        {
            label.push_back(static_cast<wchar_t>(0x4e00 + row * 42 + col));
        }
        std::string text(label.size() * 3, '\0');
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, label.data(), static_cast<int>(label.size()),
                                text.data(), static_cast<int>(text.size()), nullptr,
                                nullptr) != static_cast<int>(text.size()))
        {
            return false;
        }
        a_widgets.push_back({cue::GameUiKind::Label, {0, row / 16.0f, 1, 1.0f / 16}, text});
    }
    const auto canvasBytes = std::size_t{a_canvas.width} * a_canvas.height * 4;
    if (!render(0, canvasBytes, canvasBytes))
    {
        return false;
    }
    // 同じ画面に戻った際、退避前の枠が参照していた古い世代を誤用しない
    a_widgets = saved;
    return render(1, 1, 32768) && render(0, 1, 32768) && render(1, 0, 0);
}

/// @brief 既存の論理座標を固定し、フレーム枠・フォント・拡大後の出力を順に検証する
bool check_game_ui(const cue::dx12::DX12ResourceContext &a_resources, cue::dx12::DX12RenderDevice &a_device,
                   cue::dx12::DX12CommandPool &a_pool, cue::dx12::DX12SwapChain &a_swapChain)
{
    std::wstring path(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size())
    {
        return false;
    }
    path.resize(length);
    cue::dx12::GameUiText text;
    const auto file =
        std::filesystem::path(path).parent_path() / "EngineResources/Fonts/NotoSansJP-VariableFont_wght.ttf";
    if (!text.initialize(file) || !check_ui_text(text))
    {
        std::fprintf(stderr, "GameUi font test failed\n");
        return false;
    }
    std::vector<cue::GameUiShape> shapes;
    cue::dx12::SceneMaterialSet materials;
    if (!prepare_ui_image(materials, *a_device.device(), a_pool, a_swapChain))
    {
        return false;
    }
    std::vector widgets{cue::GameUiWidget{
        cue::GameUiKind::Button, {124.0f / 1920, 444.0f / 1080, 192.0f / 1920, 60.0f / 1080}, "作戦開始"}};
    cue::dx12::DX12MainFrameGraphConfig config;
    config.clearColor = {0.2f, 0.4f, 0.6f, 1.0f};
    config.configure = [&](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle)
    {
        auto output = a_graph.begin_output();
        if (!output.has_value())
        {
            return output;
        }
        const auto view = a_graph.output_viewport();
        return a_graph.add_pass(cue::dx12::make_game_ui_pass(
            *a_device.device(), view.width ? "BackBuffer" : "FinalColorTexture",
            [&]() { return cue::dx12::GameUiView{widgets, 0, shapes}; }, [&]() { return &materials; }, view));
    };
    auto built = cue::dx12::DX12MainFrameGraph::create(a_resources, a_swapChain, std::move(config));
    if (!built.has_value())
    {
        std::fprintf(stderr, "GameUi build: %s\n", built.try_error()->operation.c_str());
        return false;
    }
    auto graph = built.take_value();
    std::vector<std::uint32_t> pixels;
    struct Output final
    {
        unsigned width, height;
        int font;
    };
    // 論理 960×540 の Borderless。最後の横長出力では左右の余白を UI に含めない
    constexpr Output sizes[] = {{960, 540, 20},   {1280, 720, 27},  {1366, 768, 28}, {1920, 1080, 40}, {2560, 1440, 53},
                                {3840, 2160, 80}, {1920, 1080, 40}, {1600, 720, 27}, {1280, 960, 27}};
    for (auto [width, height, font] : sizes)
    {
        const auto view = cue::fit_display(width, height, 16, 9);
        const auto canvas = cue::dx12::game_ui_canvas(view.width, view.height);
        if ((canvas.fontWidth64 + 32) / 64 != font || (canvas.fontHeight64 + 32) / 64 != font ||
            !text.set_pixel_size(canvas.fontWidth64, canvas.fontHeight64) ||
            !cue::dx12::rasterize_game_ui(widgets, pixels, text, canvas).has_value() ||
            pixels.size() != view.width * view.height || !graph->resize(a_resources, width, height).has_value())
        {
            return false;
        }
        const auto verify = [&](std::span<const std::byte> a_bytes, unsigned a_pitch)
        { return check_ui_pixels(a_bytes, a_pitch, view, widgets.front(), pixels); };
        // 同じ UI の再表示で別枠の初回転送と一巡後のキャッシュも確認する
        const unsigned frames = width == 1920 || width == 3840 ? 3u : 1u;
        for (unsigned frame = 0; frame < frames; ++frame)
        {
#if defined(CUE_ENABLE_TRACYX)
            const auto before = cue::traced_upload_bytes();
#endif
            if (!check_resized_pixels(a_device, *graph, a_swapChain, a_pool, width, height, frame % 2, false, verify))
            {
                std::fprintf(stderr, "GameUi output: %ux%u frame %u\n", width, height, frame);
                return false;
            }
#if defined(CUE_ENABLE_TRACYX)
            // 単独実行の Graph で Upload を使うのは UI だけ。変更なしの枠は二巡目に転送しない
            const auto written = cue::traced_upload_bytes() - before;
            std::printf("UI frame=%u uploadBytes=%llu\n", frame, static_cast<unsigned long long>(written));
            if (frame < 2 ? (written == 0 || written >= pixels.size()) : written != 0)
            {
                return false;
            }
#endif
        }
        if (width == 3840 && !check_ui_atlas(a_device, *graph, a_swapChain, a_pool, widgets, text, canvas))
        {
            std::fprintf(stderr, "GameUi atlas transition failed\n");
            return false;
        }
    }
    cue::GameUiStyle style{{0, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 0, 0, 1}, 3, 12, 6, 1};
    for (unsigned h : {720u, 1080u, 1440u, 2160u})
    {
        const unsigned w = h * 16 / 9;
        if (!graph->resize(a_resources, w, h).has_value())
        {
            return false;
        }
        widgets = {{cue::GameUiKind::Bar, {0.7f, 0.1f, 0.25f, 0.1f}, {}, 0.5f, false, {}, style},
                   {cue::GameUiKind::Button, {0.375f, 0.05f, 0.25f, 0.1f}, "作戦開始", 0, false, {}, style},
                   {cue::GameUiKind::Bar, {0.1f, 0.3f, 0.1f, 0.1f}, {}, 1}};
        widgets[1].style->background[3] = 0.5f;
        for (unsigned frame = 0; frame < 4; ++frame)
        {
            const float offset = frame == 2 ? 0.06f : 0.0f;
            shapes = hud_shapes(offset);
            if (frame == 2)
            {
                // 進捗と図形の変化だけで画面全体や文字を再転送しない
                widgets[0].fraction = 0.75f;
            }
            if (frame == 3)
            {
                widgets.clear();
            }
#if defined(CUE_ENABLE_TRACYX)
            const auto before = cue::traced_upload_bytes();
#endif
            if (!check_resized_pixels(
                    a_device, *graph, a_swapChain, a_pool, w, h, frame % 2, false,
                    [&](std::span<const std::byte> a_pixels, unsigned a_pitch)
                    { return check_hud_pixels(a_pixels, a_pitch, {0, 0, w, h}, offset, !widgets.empty()); }))
            {
                std::fprintf(stderr, "HUD failed %ux%u frame %u\n", w, h, frame);
                return false;
            }
#if defined(CUE_ENABLE_TRACYX)
            const auto bytes = cue::traced_upload_bytes() - before;
            std::printf("HUD %ux%u frame=%u uploadBytes=%llu\n", w, h, frame, static_cast<unsigned long long>(bytes));
            if (frame >= 2 && (bytes == 0 || bytes > 4096))
            {
                return false;
            }
#endif
        }
        using Kind = cue::GameUiShapeKind;
        cue::GameUiShape panel{Kind::Image, {0.1f, 0.1f, 0.25f, 0.25f}, {1, 1, 1, 1}};
        panel.textureAssetId = materials.ids.begin()->first;
        panel.slices = {8, 8, 8, 8};
        shapes = {panel, panel};
        shapes[1].geometry = {0.45f, 0.1f, 12.f / 960, 10.f / 540};
        auto image = panel;
        image.slices = {};
        image.geometry = {-72.f / 960, 0.1f, 0.1f, 96.f / 540};
        shapes.push_back(image);
        image.geometry[0] = 0.7f;
        image.pivot = {0, 0};
        image.rotationDegrees = 90;
        image.color = {0.5f, 1, 1, 0.5f};
        image.layer = 2;
        shapes.push_back(image);
        shapes.push_back({Kind::Rect, {0.59f, 0.08f, 0.12f, 0.23f}, {0, 0, 1, 1}, 0, 1});
        shapes.push_back({Kind::Rect, {0.62f, 0.17f, 0.02f, 0.03f}, {1, 1, 1, 1}, 0, 2});
        shapes.push_back({Kind::Polygon,
                          {},
                          {1, 0, 0, 0.5f},
                          0,
                          2,
                          {{0.1f, 0.5f}, {0.35f, 0.5f}, {0.35f, 0.6f}, {0.25f, 0.6f}, {0.25f, 0.75f}, {0.1f, 0.75f}}});
        shapes.push_back(
            {Kind::Polygon, {}, {0, 1, 1, 1}, 4, 2, {{0.4f, 0.6f}, {0.5f, 0.7f}, {0.6f, 0.6f}, {0.5f, 0.5f}}});
        for (unsigned frame = 0; frame < 2; ++frame)
        {
            if (frame == 1)
            {
                shapes.resize(2);
            }
            // 最後の画像だけの画面で公開世代を外す。提出前に破棄されず、同じ画素を取得できること
            const auto releaseTable = [&]()
            {
                if (h != 2160 || frame != 1)
                {
                    return true;
                }
                const std::weak_ptr table = materials.textures;
                materials.textures.reset();
                return !table.expired();
            };
            if (!check_resized_pixels(
                    a_device, *graph, a_swapChain, a_pool, w, h, frame, false,
                    [&](std::span<const std::byte> pixels, unsigned pitch)
                    { return check_decoration_pixels(pixels, pitch, w, frame == 1); }, releaseTable))
            {
                return false;
            }
        }
        std::printf("Polygon, tinted image and NineSlice passed %ux%u\n", w, h);
    }
    return graph->shutdown().has_value();
}

#include "DX12GameUiBenchmark.inl"

/// @brief WARP 上で連続 Resize、再構築 Callback、GPU 待機と表示画素を一つの寿命で検証する
int run_resize_tests(cue::dx12::AdapterSelection a_adapter, bool a_gameUi = false, unsigned a_height = 0,
                     bool a_dynamic = false)
{
    std::fprintf(stderr, "MainFrameGraph resize: create owners\n");
    auto systemResult = cue::create_windows_window_system();
    auto deviceResult = cue::dx12::DX12RenderDevice::create(a_adapter);
    if (!systemResult.has_value() || !deviceResult.has_value())
    {
        return 101;
    }
    auto system = systemResult.take_value();
    auto device = deviceResult.take_value();
    auto windowResult = system->create_window({"CueEngine Graph Resize Test", {64, 64}});
    if (!windowResult.has_value())
    {
        return 102;
    }
    auto window = windowResult.take_value();
    auto handleResult = cue::borrow_windows_window_handle(*window);
    if (!handleResult.has_value() || !window->show().has_value())
    {
        return 103;
    }
#if defined(_DEBUG)
    Microsoft::WRL::ComPtr<ID3D12Device> probe = device->device();
    Microsoft::WRL::ComPtr<ID3D12InfoQueue> infoQueue;
    if (FAILED(probe.As(&infoQueue)))
    {
        return 104;
    }
    infoQueue->ClearStoredMessages();
#endif
    // 小さい Heap のまま繰り返し再構築し、旧 RTV／SRV が返却されない場合は容量不足で失敗させる
    constexpr std::uint32_t k_capacity = 8;
    auto rtvResult =
        cue::dx12::DX12DescriptorAllocator::create(*device->device(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, k_capacity);
    auto srvResult = cue::dx12::DX12DescriptorAllocator::create(
        *device->device(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, k_capacity, true);
    auto pipelineResult = cue::dx12::DX12PipelineManager::create(*device);
    auto commandPoolResult = cue::dx12::DX12CommandPool::create(*device);
    auto queuePoolResult = cue::dx12::DX12QueuePool::create(*device);
    if (!rtvResult.has_value() || !srvResult.has_value() || !pipelineResult.has_value() ||
        !commandPoolResult.has_value() || !queuePoolResult.has_value())
    {
        return 105;
    }
    auto rtv = rtvResult.take_value();
    auto srv = srvResult.take_value();
    auto pipelines = pipelineResult.take_value();
    auto commandPool = commandPoolResult.take_value();
    auto queuePool = queuePoolResult.take_value();
    auto viewsResult = cue::dx12::DX12ViewManager::create(*device, *rtv, *srv);
    if (!viewsResult.has_value())
    {
        return 106;
    }
    auto views = viewsResult.take_value();
    const cue::dx12::DX12ResourceContext resources{*device, *views, *pipelines};
    auto queueResult = cue::dx12::DX12GpuCommandQueue::create(*device->device(), cue::QueueType::Graphics, 0);
    if (!queueResult.has_value())
    {
        return 107;
    }
    cue::queueLease queue(queueResult.take_value().release(), [](cue::IQueueContext *a_queue) { delete a_queue; });
    cue::dx12::DX12SwapChainConfig initial{64, 64, 2, DXGI_FORMAT_R8G8B8A8_UNORM, false, true};
    if (a_gameUi)
    {
        initial.display = {960, 540, 60, cue::DisplayMode::Borderless};
    }
    auto swapResult = cue::dx12::DX12SwapChain::create(resources, std::move(queue), *handleResult.try_value(), initial);
    if (!swapResult.has_value())
    {
        return 108;
    }
    auto swapChain = swapResult.take_value();
    if (a_gameUi)
    {
        const bool valid = a_height
                               ? benchmark_game_ui(resources, *device, *commandPool, *swapChain, a_height, a_dynamic)
                               : check_game_ui(resources, *device, *commandPool, *swapChain);
        const auto stopped = swapChain->shutdown();
#if defined(_DEBUG)
        if (!check_resize_messages(*infoQueue.Get(), false))
        {
            return 133;
        }
#endif
        return valid && stopped.has_value() ? 0 : 133;
    }
    int configureCount = 0;
    int factoryCount = 0;
    int passCount = 0;
    bool enabled = true;
    cue::FrameGraphResourceHandle finalColor;
    cue::dx12::DX12MainFrameGraphConfig config;
    config.clearColor = {0.2f, 0.4f, 0.6f, 1.0f};
    config.configure = [&](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle a_color)
    {
        ++configureCount;
        finalColor = a_color;
        return a_graph.add_pass(std::make_unique<TestPass>(a_color, passCount, enabled));
    };
    config.displayPassFactory = [&factoryCount]() -> std::unique_ptr<cue::FrameGraphPass>
    {
        ++factoryCount;
        return std::make_unique<cue::PresentToSwapChainPass>();
    };
    auto graphResult = cue::dx12::DX12MainFrameGraph::create(resources, *swapChain, std::move(config));
    if (!graphResult.has_value())
    {
        return 109;
    }
    auto graph = graphResult.take_value();
    const auto initialHandle = finalColor;
    auto *initialBuffer = swapChain->back_buffer(0);
    auto *graphicsQueue = swapChain->graphics_queue();
    const bool isTearingEnabled = swapChain->is_tearing_enabled();
    if (configureCount != 1 || factoryCount != 1 || graph->resize(resources, 0, 64).has_value() ||
        graph->resize(resources, 64, 0).has_value() || !graph->resize(resources, 64, 64).has_value() ||
        configureCount != 1 || factoryCount != 1 || finalColor.graphId != initialHandle.graphId ||
        swapChain->back_buffer(0) != initialBuffer)
    {
        return 110;
    }
    const std::array<std::array<std::uint32_t, 2>, 7> sizes{
        {{96, 48}, {33, 79}, {128, 96}, {32, 32}, {75, 51}, {64, 64}, {160, 90}}};
    auto previousHandle = initialHandle;
    std::uint32_t frameIndex = 0;
    for (const auto size : sizes)
    {
        std::fprintf(stderr, "MainFrameGraph resize: %u x %u, frame %u\n", size[0], size[1], frameIndex);
        // CPU 側で Fence を待たず次の Resize を要求し、Graph が提出済み枠を待ってから解放する経路を通す
        auto submitted = graph->execute(frameIndex, {*commandPool, *queuePool});
        if (!submitted.has_value() || !*submitted.try_value())
        {
            if (auto *error = submitted.try_error())
            {
                std::fprintf(stderr, "MainFrameGraph execute: %s, native %lld\n", error->operation.c_str(),
                             static_cast<long long>(error->nativeCode));
            }
            return 111;
        }
        auto resized = graph->resize(resources, size[0], size[1]);
        if (!resized.has_value())
        {
            auto *error = resized.try_error();
            std::fprintf(stderr, "MainFrameGraph resize: %s, native %lld\n", error->operation.c_str(),
                         static_cast<long long>(error->nativeCode));
            return 111;
        }
        if (finalColor.graphId == previousHandle.graphId || configureCount != factoryCount ||
            swapChain->graphics_queue() != graphicsQueue || swapChain->is_tearing_enabled() != isTearingEnabled)
        {
            return 111;
        }
        const auto &color = graph->plan().resources()[finalColor.index];
        if (color.handle.graphId != finalColor.graphId || color.textureDesc.width != size[0] ||
            color.textureDesc.height != size[1] ||
            !check_resized_pixels(*device, *graph, *swapChain, *commandPool, size[0], size[1], frameIndex))
        {
            return 112;
        }
        previousHandle = finalColor;
        frameIndex = (frameIndex + 1) % 2;
    }
    if (configureCount != 8 || factoryCount != 8 || passCount != 14 || !graph->shutdown().has_value())
    {
        return 113;
    }
    graph.reset();
    std::fprintf(stderr, "MainFrameGraph resize: stale handle and one-shot rejection\n");
    // 旧 Graph の Handle を新しい Pass に渡しても、世代の違いを Build で検出して受け付けない
    cue::dx12::DX12MainFrameGraphConfig staleConfig;
    staleConfig.configure = [&](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle)
    { return a_graph.add_pass(std::make_unique<TestPass>(initialHandle, passCount, enabled)); };
    if (cue::dx12::DX12MainFrameGraph::create(resources, *swapChain, std::move(staleConfig)).has_value())
    {
        return 122;
    }
    // 一度だけ渡す独自 Pass は作り直せないため、サイズ変更前に失敗して旧 Graph を維持する
    cue::dx12::DX12MainFrameGraphConfig oneShotConfig;
    oneShotConfig.clearColor = {0.2f, 0.4f, 0.6f, 1.0f};
    oneShotConfig.displayPass = std::make_unique<cue::PresentToSwapChainPass>();
    auto oneShotResult = cue::dx12::DX12MainFrameGraph::create(resources, *swapChain, std::move(oneShotConfig));
    if (!oneShotResult.has_value())
    {
        return 114;
    }
    auto oneShot = oneShotResult.take_value();
    const auto oneShotGraphId = oneShot->plan().resources()[0].handle.graphId;
    if (oneShot->resize(resources, 80, 60).has_value() ||
        oneShot->plan().resources()[0].handle.graphId != oneShotGraphId ||
        !check_resized_pixels(*device, *oneShot, *swapChain, *commandPool, 160, 90, 0) ||
        !oneShot->shutdown().has_value() || oneShot->resize(resources, 80, 60).has_value())
    {
        return 115;
    }
    oneShot.reset();
    std::fprintf(stderr, "MainFrameGraph resize: default pass rebuild\n");
    // Factory のない標準表示は組み込み Pass を再生成し、既定経路でも Resize 後の描画を継続する
    cue::dx12::DX12MainFrameGraphConfig defaultConfig;
    defaultConfig.clearColor = {0.2f, 0.4f, 0.6f, 1.0f};
    auto defaultResult = cue::dx12::DX12MainFrameGraph::create(resources, *swapChain, std::move(defaultConfig));
    if (!defaultResult.has_value())
    {
        return 120;
    }
    auto defaultGraph = defaultResult.take_value();
    if (!defaultGraph->resize(resources, 80, 60).has_value() ||
        !check_resized_pixels(*device, *defaultGraph, *swapChain, *commandPool, 80, 60, 1) ||
        !defaultGraph->shutdown().has_value())
    {
        return 121;
    }
    defaultGraph.reset();
    std::fprintf(stderr, "MainFrameGraph resize: factory failure and recovery\n");
    // Graph 再構築の失敗後は実体のない Graph を実行させず、同じ寸法への再試行で復帰させる
    bool failFactory = false;
    bool throwFactory = false;
    int recoveryFactoryCount = 0;
    cue::dx12::DX12MainFrameGraphConfig recoveryConfig;
    recoveryConfig.clearColor = {0.2f, 0.4f, 0.6f, 1.0f};
    recoveryConfig.displayPassFactory = [&]() -> std::unique_ptr<cue::FrameGraphPass>
    {
        ++recoveryFactoryCount;
        if (throwFactory)
        {
            throw std::runtime_error("Resize display factory failure");
        }
        return failFactory ? nullptr : std::make_unique<cue::PresentToSwapChainPass>();
    };
    auto recoveryResult = cue::dx12::DX12MainFrameGraph::create(resources, *swapChain, std::move(recoveryConfig));
    if (!recoveryResult.has_value())
    {
        return 123;
    }
    auto recovery = recoveryResult.take_value();
    const std::array<std::array<std::uint32_t, 2>, 2> recoverySizes{{{96, 72}, {110, 70}}};
    for (std::uint32_t index = 0; index < recoverySizes.size(); ++index)
    {
        failFactory = index == 0;
        throwFactory = index == 1;
        const auto size = recoverySizes[index];
        auto failedResize = recovery->resize(resources, size[0], size[1]);
        auto stoppedExecution = recovery->execute(index, {*commandPool, *queuePool});
        const auto expectedCategory =
            throwFactory ? cue::ErrorCategory::PlatformFailure : cue::ErrorCategory::InvalidState;
        if (failedResize.has_value() || failedResize.try_error()->category != expectedCategory ||
            stoppedExecution.has_value() ||
            stoppedExecution.try_error()->category != cue::ErrorCategory::InvalidState || !swapChain->back_buffer(0) ||
            swapChain->back_buffer(0)->GetDesc().Width != size[0] ||
            swapChain->back_buffer(0)->GetDesc().Height != size[1])
        {
            return 124;
        }
        // SwapChain は既に新しい寸法でも、Graph の実体がない状態では再構築を省略しない
        failFactory = false;
        throwFactory = false;
        if (!recovery->resize(resources, size[0], size[1]).has_value() ||
            !check_resized_pixels(*device, *recovery, *swapChain, *commandPool, size[0], size[1], index))
        {
            return 125;
        }
    }
    if (recoveryFactoryCount != 5 || !recovery->shutdown().has_value())
    {
        return 126;
    }
    recovery.reset();
    if (!check_setup_recovery(resources, *swapChain))
    {
        return 132;
    }
    // 160 x 90 の表示で 4:3 を指定したとき、左右 20 画素だけが黒くなる
    if (!swapChain->shutdown().has_value())
    {
        return 128;
    }
    auto fresh = cue::dx12::DX12GpuCommandQueue::create(*device->device(), cue::QueueType::Graphics, 0);
    if (!fresh.has_value())
    {
        return 129;
    }
    cue::queueLease second(fresh.take_value().release(), [](cue::IQueueContext *a_queue) { delete a_queue; });
    cue::dx12::DX12SwapChainConfig presentation{160, 90};
    presentation.display.aspectWidth = 4;
    presentation.display.aspectHeight = 3;
    auto fixed = cue::dx12::DX12SwapChain::create(resources, std::move(second), *handleResult.try_value(), presentation);
    if (!fixed.has_value())
    {
        return 130;
    }
    swapChain = fixed.take_value();
    cue::dx12::DX12MainFrameGraphConfig bars;
    bars.clearColor = {0.2f, 0.4f, 0.6f, 1.0f};
    auto letterbox = cue::dx12::DX12MainFrameGraph::create(resources, *swapChain, std::move(bars));
    if (!letterbox.has_value() ||
        !check_resized_pixels(*device, **letterbox.try_value(), *swapChain, *commandPool, 160, 90, 0, true) ||
        !(*letterbox.try_value())->shutdown().has_value())
    {
        return 131;
    }
    letterbox.take_value().reset();
    std::fprintf(stderr, "MainFrameGraph resize: owner shutdown and descriptor check\n");
    if (!commandPool->shutdown().has_value() || !queuePool->shutdown().has_value() ||
        !swapChain->shutdown().has_value() || !check_free_descriptors(*rtv, k_capacity) ||
        !check_free_descriptors(*srv, k_capacity))
    {
        return 116;
    }
#if defined(_DEBUG)
    // Leak Probe が Device を保持する正常停止では Live Device Warning が出るため、この診断時だけ停止を解除する
    // Error／Corruption は停止対象のままとし、残存 Object は InfoQueue の内容で検証する
    if (FAILED(infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, false)))
    {
        return 127;
    }
#endif
    // D3D12Device 自身と診断 Interface 以外の Owner を破棄してから Leak 診断を行う
    commandPool.reset();
    queuePool.reset();
    swapChain.reset();
    pipelines.reset();
    views.reset();
    rtv.reset();
    srv.reset();
    device.reset();
#if defined(_DEBUG)
    std::fprintf(stderr, "MainFrameGraph resize: inspect debug messages\n");
    if (!check_resize_messages(*infoQueue.Get(), false))
    {
        return 117;
    }
    infoQueue->ClearStoredMessages();
    std::fprintf(stderr, "MainFrameGraph resize: report live device objects\n");
    Microsoft::WRL::ComPtr<ID3D12DebugDevice> debug;
    if (FAILED(probe.As(&debug)) ||
        FAILED(debug->ReportLiveDeviceObjects(
            static_cast<D3D12_RLDO_FLAGS>(D3D12_RLDO_DETAIL | D3D12_RLDO_IGNORE_INTERNAL))) ||
        !check_resize_messages(*infoQueue.Get(), true))
    {
        return 118;
    }
#endif
    return window->destroy().has_value() && system->pump_events().has_value() ? 0 : 119;
}
} // namespace

/// @brief 固定 Main Graph だけで Clear 色を表示できることを確認する
int main(int a_count, char **a_args)
{
    if (a_count == 4 && std::strcmp(a_args[1], "--game-ui-benchmark") == 0)
    {
        const std::string_view height = a_args[2], mode = a_args[3];
        if ((height != "1080" && height != "2160") || (mode != "static" && mode != "hud"))
        {
            return 2;
        }
        return run_resize_tests(cue::dx12::AdapterSelection::HardwareOnly, true, height == "1080" ? 1080u : 2160u,
                                mode == "hud");
    }
    if (a_count == 2 && std::strcmp(a_args[1], "--game-ui-hardware") == 0)
    {
        return run_resize_tests(cue::dx12::AdapterSelection::HardwareOnly, true);
    }
    if (a_count == 2 && std::strcmp(a_args[1], "--game-ui") == 0)
    {
        return run_resize_tests(cue::dx12::AdapterSelection::Warp, true);
    }
    const auto adapter = a_count == 2 && std::strcmp(a_args[1], "--hardware") == 0
                             ? cue::dx12::AdapterSelection::HardwareOnly : cue::dx12::AdapterSelection::Warp;
    std::fprintf(stderr, "MainFrameGraph: original graph tests\n");
    const auto result = run_tests(adapter);
    if (result != 0)
    {
        std::fprintf(stderr, "MainFrameGraph: original graph tests failed, code %d\n", result);
        return result;
    }
    const auto resizeResult = run_resize_tests(adapter);
    std::fprintf(stderr, "MainFrameGraph: resize tests completed, code %d\n", resizeResult);
    return resizeResult;
}
