#include "DX12ScenePostProcess.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <memory>
#include <string>
#include <utility>

#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12GpuResource.h>
#include <Math/Projection.h>
#include <SceneRender/SceneRenderer.h>

namespace cue::dx12
{
namespace
{
struct PostInputs final
{
    std::function<ScenePostFrame()> snapshot;
    FrameGraphResourceHandle hdr;
    FrameGraphResourceHandle depth;
    FrameGraphResourceHandle motion;
    FrameGraphResourceHandle basis;
    FrameGraphResourceHandle indirect;
    // 半分・1/4・1/8 の縮小と 1/4・半分への復元。出力を入力と兼用しない
    std::array<FrameGraphResourceHandle, 5> glow{};
    PipelineStateHandle bloomPipeline;
    FrameGraphResourceHandle bokeh;
    FrameGraphResourceHandle outputDepth;
    FrameGraphResourceHandle exposure;
    FrameGraphResourceHandle output;
    bool secondary;
};

/// @brief 入力を変更せず、同一 View の 64 階級と露出倍率だけを GPU 上に残す
class MeasureExposure final : public FrameGraphPass
{
  public:
    /// @brief Graph ごとに新しい入力を保持する
    explicit MeasureExposure(std::shared_ptr<PostInputs> a_inputs) : m_inputs(std::move(a_inputs)) {}

    /// @brief 計測で二つの View を区別する
    const char *name() const noexcept override
    {
        return m_inputs->secondary ? "Secondary.Exposure" : "Scene.Exposure";
    }

    /// @brief 色の生成から表示変換までの順序を Graphics Queue 内に保つ
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief ヒストグラムと露出の計算に使う専用 Buffer を作成する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto &inputs = *m_inputs;
        auto hdr = a_builder.get_texture(inputs.secondary ? "Secondary.Hdr" : "Scene.Hdr");
        auto depth = a_builder.get_texture(inputs.secondary ? "SecondaryViewDepth" : "SceneDepth");
        auto output = a_builder.get_texture(inputs.secondary ? k_secondaryViewColor : "FinalColorTexture");
        if (!hdr.has_value() || !depth.has_value() || !output.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Exposure.targets"});
        }
        inputs.hdr = hdr.take_value();
        inputs.depth = depth.take_value();
        inputs.output = output.take_value();
        auto motion = a_builder.get_texture(inputs.secondary ? "Secondary.Motion" : "Scene.Motion");
        if (!motion.has_value())
        {
            return Result<void>::failure(*motion.try_error());
        }
        inputs.motion = motion.take_value();
        auto basis = a_builder.get_texture(inputs.secondary ? "Secondary.PostSurface" : "Scene.PostSurface");
        auto share = a_builder.get_texture(inputs.secondary ? "Secondary.IndirectShare" : "Scene.IndirectShare");
        if (!basis.has_value() || !share.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "PostProcess.surfaces"});
        }
        inputs.basis = basis.take_value();
        inputs.indirect = share.take_value();
        auto exposure = a_builder.create_transient_buffer(std::string(name()) + ".Histogram",
            {65 * sizeof(std::uint32_t), GpuMemoryUsage::Default, true}, false);
        if (!exposure.has_value())
        {
            return Result<void>::failure(*exposure.try_error());
        }
        inputs.exposure = exposure.take_value();
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::SrvTable, ShaderVisibility::All, 0},
                           {RootParameterType::UnorderedAccess, ShaderVisibility::All, 0},
                           {RootParameterType::Constants, ShaderVisibility::All, 1, 0, 2}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto shader = a_builder.create_shader_blob({std::string(name()) + ".CS",
            "Hlsl/ScenePostProcess.hlsl", "measure_luminance", ShaderStage::Compute});
        if (!shader.has_value())
        {
            return Result<void>::failure(*shader.try_error());
        }
        auto pipeline = a_builder.create_compute_pipeline({name(), signature.take_value(), shader.take_value()});
        if (!pipeline.has_value())
        {
            return Result<void>::failure(*pipeline.try_error());
        }
        m_pipeline = pipeline.take_value();
        return Result<void>::success();
    }

    /// @brief 露出は現在の色に対して毎回上書きする
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        auto result = a_builder.use(m_inputs->hdr, FrameGraphAccess::Read, FrameGraphResourceState::NonPixelShaderRead);
        if (!result.has_value())
        {
            return result;
        }
        return a_builder.use(m_inputs->exposure, FrameGraphAccess::Write, FrameGraphResourceState::UnorderedAccess);
    }

    /// @brief 非表示時と手動露出時はヒストグラムの Dispatch を省く
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto frame = m_inputs->snapshot();
        if (!frame.isVisible || !frame.options.autoExposure || frame.display != SceneDisplay::Lit)
        {
            return Result<void>::success();
        }
        auto result = a_context.set_compute_pipeline(m_pipeline);
        if (result.has_value())
        {
            result = a_context.bind_texture2d(m_inputs->hdr, 0);
        }
        if (result.has_value())
        {
            result = a_context.bind_buffer_uav(m_inputs->exposure, 1);
        }
        if (!result.has_value())
        {
            return result;
        }
        result = a_context.set_root_constants(2, std::array{frame.sample.width, frame.sample.height});
        if (!result.has_value())
        {
            return result;
        }
        return a_context.dispatch(1, 1, 1);
    }

  private:
    std::shared_ptr<PostInputs> m_inputs;
    PipelineStateHandle m_pipeline;
};

/// @brief 各段の読取元と書込先を別に宣言し、Graphics Queue 上で順に縮小・合成する
class BloomPass final : public FrameGraphPass
{
  public:
    /// @brief 各 View で段階名を分け、計測区間と一致させる
    BloomPass(std::shared_ptr<PostInputs> a_inputs, std::size_t a_stage)
        : m_inputs(std::move(a_inputs)), m_stage(a_stage),
          m_name(std::string(m_inputs->secondary ? "Secondary.Bloom." : "Scene.Bloom.") + k_names[a_stage])
    {
    }

    /// @brief 解像度が同じ段でも拡大・縮小を区別する
    const char *name() const noexcept override { return m_name.c_str(); }

    /// @brief HDR の書込から表示変換まで同一の Queue を使う
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief Graph 再構築時は最初の段で共通 PSO を更新する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto &inputs = *m_inputs;
        auto hdr = a_builder.texture_desc(inputs.hdr);
        if (!hdr.has_value())
        {
            return Result<void>::failure(*hdr.try_error());
        }
        auto desc = hdr.take_value();
        desc.width = extent(desc.width, m_stage);
        desc.height = extent(desc.height, m_stage);
        desc.clearColor = {};
        auto target = a_builder.create_transient_texture2d(m_name, desc);
        if (!target.has_value())
        {
            return Result<void>::failure(*target.try_error());
        }
        inputs.glow[m_stage] = target.take_value();
        if (m_stage != 0)
        {
            return Result<void>::success();
        }
        RootSignatureDesc root;
        root.name = m_name + ".Root";
        root.parameters = {{RootParameterType::SrvTable, ShaderVisibility::Pixel, 0},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 4},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 2, 0, 7}};
        root.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto vertex = a_builder.create_shader_blob(
            {m_name + ".VS", "Hlsl/FullscreenTriangle.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        auto pixel = a_builder.create_shader_blob(
            {m_name + ".PS", "Hlsl/ScenePostProcess.hlsl", "ps_bloom", ShaderStage::Pixel});
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = m_name + ".Pipeline";
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = desc.format;
        auto state = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!state.has_value())
        {
            return Result<void>::failure(*state.try_error());
        }
        inputs.bloomPipeline = state.take_value();
        return Result<void>::success();
    }

    /// @brief 復元時には同じ解像度の縮小元も読み、離れた段同士の Alias を防ぐ
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        auto read = a_builder.use(source(), FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead);
        if (read.has_value() && m_stage > 2)
        {
            read = a_builder.use(detail(), FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead);
        }
        if (!read.has_value())
        {
            return read;
        }
        // 有効範囲は全画素上書きし、無効時には後段で一切参照しない
        return a_builder.write_attachment(m_inputs->glow[m_stage],
                                          {FrameGraphLoad::Discard, FrameGraphStore::Preserve});
    }

    /// @brief 奇数幅では末尾を切り上げ、未描画領域を次段へ混ぜない
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto frame = m_inputs->snapshot();
        if (!frame.isVisible || frame.display != SceneDisplay::Lit || frame.options.bloom == 0)
        {
            return Result<void>::success();
        }
        const auto w = frame.sample.width;
        const auto h = frame.sample.height;
        const auto width = extent(w, m_stage);
        const auto height = extent(h, m_stage);
        const std::array constants = {m_stage ? extent(w, m_stage - 1) : w, m_stage ? extent(h, m_stage - 1) : h,
            width, height, m_stage == 0 ? 0u : (m_stage < 3 ? 1u : 2u),
            std::bit_cast<std::uint32_t>(frame.options.threshold), std::bit_cast<std::uint32_t>(frame.options.bloomSpread)};
        auto result = a_context.set_graphics_pipeline(m_inputs->bloomPipeline);
        // 内部解像度が小さいとき、線形補間の隣接画素に未描画の領域が含まれる
        // Discard 後の NaN が重み 0 でも伝播しないよう、余白がある段だけ初期化する
        if (result.has_value() &&
            (width < extent(a_context.width(), m_stage) || height < extent(a_context.height(), m_stage)))
        {
            result = a_context.clear_render_target(m_inputs->glow[m_stage], {});
        }
        if (result.has_value())
        {
            result = a_context.set_render_target(m_inputs->glow[m_stage]);
        }
        if (result.has_value())
        {
            result = a_context.set_viewport_scissor(width, height);
        }
        if (result.has_value())
        {
            result = a_context.bind_texture2d(source(), 0);
        }
        if (result.has_value())
        {
            result = a_context.bind_texture2d(detail(), 1);
        }
        if (result.has_value())
        {
            result = a_context.set_root_constants(2, constants);
        }
        if (!result.has_value())
        {
            return result;
        }
        return a_context.draw_instanced(3, 1);
    }

  private:
    /// @brief 縮小率は確保サイズと内部描画サイズの両方に適用する
    static std::uint32_t extent(std::uint32_t a_pixels, std::size_t a_stage)
    {
        constexpr std::array divisors = {2u, 4u, 8u, 4u, 2u};
        return (a_pixels + divisors[a_stage] - 1) / divisors[a_stage];
    }

    /// @brief 抽出だけは拡張 sRGB の HDR 入力を読む
    FrameGraphResourceHandle source() const { return m_stage ? m_inputs->glow[m_stage - 1] : m_inputs->hdr; }

    /// @brief 復元に使う同じ幅の画像。縮小中も有効な SRV を束縛する
    FrameGraphResourceHandle detail() const { return m_stage > 2 ? m_inputs->glow[4 - m_stage] : source(); }

    static constexpr std::array k_names = {"Extract", "Down4", "Down8", "Up4", "Up2"};
    std::shared_ptr<PostInputs> m_inputs;
    std::size_t m_stage;
    std::string m_name;
};

// 内部・出力寸法とジッター差を渡し、速度は専用の Texture から読む
struct PostConstants final
{
    math::float4x4 inverseViewProjection;
    std::array<std::uint32_t, 2> renderSize;
    std::array<std::uint32_t, 2> outputSize;
    math::float2 jitterDeltaUv;
    float occlusionRadius;
    float reflectionDistance;
    std::array<float, 4> eye;
    std::array<float, 4> exposure;
    std::array<float, 4> lens;
    std::array<float, 4> film;
    std::array<float, 2> lensWeather;
    std::uint32_t flags;
    SceneDisplay display;
    float vignette;
    float vignetteStart;
    float historyWeight;
};
// 定数 47、Texture Table 7、Root SRV と UAV 各 2 で 58 DWORD を使用する
constexpr std::uint32_t k_postWords = 47;
static_assert(sizeof(PostConstants) == k_postWords * sizeof(std::uint32_t));

/// @brief ぼかし元と出力先の焦点判定に同じカメラ相対座標・内部解像度を使う
PostConstants post_view_constants(const ScenePostFrame &a_frame)
{
    PostConstants data{};
    data.inverseViewProjection = math::float4x4::identity();
    data.renderSize = {a_frame.sample.width, a_frame.sample.height};
    const auto &settings = a_frame.options;
    data.lens = {settings.focusDistance, settings.aperture, settings.motionBlur, settings.sharpening};
    if (a_frame.camera)
    {
        // 遠方の静止カメラで大きな平行移動と透視除算を同時に反転すると残差が増える
        // カメラ相対の座標を復元し、ワールド原点が要る空と霧だけに別途視点を渡す
        auto basis = a_frame.camera->view;
        auto offset = basis.values[3];
        basis.values[3] = {0, 0, 0, 1};
        const auto projection = math::inverse(a_frame.sample.projection);
        const auto view = math::inverse(basis);
        if (projection.has_value() && view.has_value())
        {
            const auto origin = math::transform_direction(math::float3{-offset[0], -offset[1], -offset[2]},
                                                          *view.try_value());
            if (const auto *eye = origin.try_value())
            {
                data.inverseViewProjection = *projection.try_value() * *view.try_value();
                data.eye = {eye->x, eye->y, eye->z, 0.0f};
                data.flags |= 16;
            }
        }
    }
    return data;
}

/// @brief 広いボケで小さな発光面を取りこぼさないよう、各 View の HDR を 4×4 画素単位で集計する
class BokehPrefilter final : public FrameGraphPass
{
  public:
    /// @brief ハンドルは同じ View の合成 Pass と共有し、実体の寿命は Graph に委ねる
    explicit BokehPrefilter(std::shared_ptr<PostInputs> a_inputs) : m_inputs(std::move(a_inputs)) {}

    /// @brief Scene と Game の計測区間を区別する
    const char *name() const noexcept override
    {
        return m_inputs->secondary ? "Secondary.BokehPrefilter" : "Scene.BokehPrefilter";
    }

    /// @brief HDR の生成・合成と同じ Queue で実行する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief 輝度で重み付けした線形 RGB と重みを同じ Texture に格納する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        const auto hdr = a_builder.texture_desc(m_inputs->hdr);
        if (!hdr.has_value())
        {
            return Result<void>::failure(*hdr.try_error());
        }
        const GpuTexture2DDesc desc{.width = extent(hdr.try_value()->width),
                                    .height = extent(hdr.try_value()->height),
                                    .format = GpuTextureFormat::Rgba16Float,
                                    .isRenderTarget = true,
                                    .isShaderReadable = true,
                                    .clearColor = {}};
        auto target = a_builder.create_transient_texture2d(name(), desc);
        if (!target.has_value())
        {
            return Result<void>::failure(*target.try_error());
        }
        m_inputs->bokeh = target.take_value();
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::SrvTable, ShaderVisibility::Pixel, 0},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 1},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 5},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 0, 0, k_postWords}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto vertex = a_builder.create_shader_blob({std::string(name()) + ".VS",
            "Hlsl/FullscreenTriangle.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        auto pixel = a_builder.create_shader_blob({std::string(name()) + ".PS",
            "Hlsl/ScenePostProcess.hlsl", "ps_bokeh_prefilter", ShaderStage::Pixel});
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = std::string(name()) + ".Pipeline";
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = desc.format;
        auto state = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!state.has_value())
        {
            return Result<void>::failure(*state.try_error());
        }
        m_pipeline = state.take_value();
        return Result<void>::success();
    }

    /// @brief 不透明面と透過面の両方で、ピントの合った光を隣の画素へ拡散させない
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        for (auto handle : {m_inputs->hdr, m_inputs->depth, m_inputs->basis})
        {
            auto used = a_builder.use(handle, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead);
            if (!used.has_value())
            {
                return used;
            }
        }
        return a_builder.write_attachment(m_inputs->bokeh, {FrameGraphLoad::Discard, FrameGraphStore::Preserve});
    }

    /// @brief 固定の縮小画像へ全画面三角形を一度だけ描くため、開始時の破棄を Driver へ委ねられる
    [[nodiscard]] bool allows_native_render_pass() const noexcept override
    {
        return true;
    }

    /// @brief 小半径では縮小像を読まないので描画を省略する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto frame = m_inputs->snapshot();
        if (!frame.isVisible || !frame.camera || frame.display != SceneDisplay::Lit || frame.options.aperture <= 4.0f)
        {
            return Result<void>::success();
        }
        const auto width = extent(frame.sample.width);
        const auto height = extent(frame.sample.height);
        auto result = a_context.set_graphics_pipeline(m_pipeline);
        // 合成側は有効範囲内の画素だけを Load するので、内部解像度を縮小しても余白の Clear は不要
        if (result.has_value())
        {
            result = a_context.set_render_target(m_inputs->bokeh);
        }
        if (result.has_value())
        {
            result = a_context.set_viewport_scissor(width, height);
        }
        std::uint32_t parameter = 0;
        for (auto handle : {m_inputs->hdr, m_inputs->depth, m_inputs->basis})
        {
            if (!result.has_value())
            {
                return result;
            }
            result = a_context.bind_texture2d(handle, parameter++);
        }
        if (result.has_value())
        {
            const auto data = post_view_constants(frame);
            result = a_context.set_root_constants(3, std::bit_cast<std::array<std::uint32_t, k_postWords>>(data));
        }
        if (!result.has_value())
        {
            return result;
        }
        return a_context.draw_instanced(3, 1);
    }

  private:
    /// @brief 奇数寸法でも端の画素を落とさず、確保と描画で同じ寸法を使う
    static std::uint32_t extent(std::uint32_t a_pixels) { return (a_pixels + 3) / 4; }

    std::shared_ptr<PostInputs> m_inputs;
    PipelineStateHandle m_pipeline;
};

/// @brief HDR 入力と深度から表示用の色を生成し、後続の HUD 合成に渡す
class ResolveSceneColor final : public FrameGraphPass
{
  public:
    /// @brief View ごとの色と深度の履歴を Graph の再構築で破棄する
    explicit ResolveSceneColor(std::shared_ptr<PostInputs> a_inputs) : m_inputs(std::move(a_inputs)) {}

    /// @brief 計測区間を View ごとに区別する
    const char *name() const noexcept override
    {
        return m_inputs->secondary ? "Secondary.PostProcess" : "Scene.PostProcess";
    }

    /// @brief 表示色を作るため Graphics Queue を使う
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief 色と深度は同じ View の実寸で参照し、露出は専用の Root SRV を使う
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto desc = a_builder.texture_desc(m_inputs->output);
        if (!desc.has_value())
        {
            return Result<void>::failure(*desc.try_error());
        }
        // 等倍のデバッグ線と選択輪郭には、表示色に対応する復元後の深度を渡す
        GpuTexture2DDesc depth;
        depth.width = desc.try_value()->width;
        depth.height = desc.try_value()->height;
        depth.isDepthStencil = true;
        depth.format = GpuTextureFormat::D32Float;
        auto outputDepth = a_builder.create_transient_texture2d(
            m_inputs->secondary ? "Secondary.OutputDepth" : "Scene.OutputDepth", depth);
        if (!outputDepth.has_value())
        {
            return Result<void>::failure(*outputDepth.try_error());
        }
        m_inputs->outputDepth = outputDepth.take_value();
        RootSignatureDesc root;
        root.name = std::string(name()) + ".Root";
        root.parameters = {{RootParameterType::SrvTable, ShaderVisibility::Pixel, 0},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 1},
                           {RootParameterType::ShaderResource, ShaderVisibility::Pixel, 2},
                           {RootParameterType::Constants, ShaderVisibility::Pixel, 0, 0, k_postWords},
                           {RootParameterType::UnorderedAccess, ShaderVisibility::Pixel, 1},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 3},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 4},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 5},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 6},
                           {RootParameterType::SrvTable, ShaderVisibility::Pixel, 7}};
        root.samplers = {{0, 0, ShaderVisibility::Pixel, SamplerFilter::Linear, SamplerAddressMode::Clamp}};
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto vertex = a_builder.create_shader_blob({std::string(name()) + ".VS",
            "Hlsl/FullscreenTriangle.hlsl", "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        auto pixel = a_builder.create_shader_blob({std::string(name()) + ".PS",
            "Hlsl/ScenePostProcess.hlsl", "ps_main", ShaderStage::Pixel});
        if (!pixel.has_value())
        {
            return Result<void>::failure(*pixel.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = std::string(name()) + ".Pipeline";
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = pixel.take_value();
        pipeline.renderTargetFormat = desc.try_value()->format;
        pipeline.isDepthEnabled = true;
        pipeline.isDepthWriteEnabled = true;
        pipeline.isDepthEqualAccepted = true;
        pipeline.depthFormat = GpuTextureFormat::D32Float;
        auto state = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!state.has_value())
        {
            return Result<void>::failure(*state.try_error());
        }
        m_pipeline = state.take_value();
        return Result<void>::success();
    }

    /// @brief HDR と深度は SRV 専用にし、出力先との同時読み書きを避ける
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        for (auto handle : {m_inputs->hdr, m_inputs->depth, m_inputs->exposure, m_inputs->motion,
                            m_inputs->glow.back(), m_inputs->basis, m_inputs->indirect, m_inputs->bokeh})
        {
            auto used = a_builder.use(handle, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead);
            if (!used.has_value())
            {
                return used;
            }
        }
        auto depth = a_builder.use(m_inputs->outputDepth, FrameGraphAccess::Write, FrameGraphResourceState::DepthWrite);
        if (!depth.has_value())
        {
            return depth;
        }
        // MeshPass が初期化するのは HDR のみ。Editor は FinalColor の先行 Clear を省略できるため、
        // 主・副 View とも Alias の有効化後に出力先を初期化し、非表示時にも未定義の面を残さない
        return a_builder.write_attachment(m_inputs->output, {FrameGraphLoad::Clear, FrameGraphStore::Preserve});
    }

    /// @brief 失敗した記録の色を次回の時間補間へ公開しない
    void on_frame_submitted(std::uint32_t) noexcept override
    {
        m_wroteHistory = m_pendingHistory;
    }

    /// @brief 速度と同じ履歴の有効性で判断し、設定変更直後は空間補間だけで再開する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        m_pendingHistory = false;
        const auto frame = m_inputs->snapshot();
        if (!frame.isVisible)
        {
            return Result<void>::success();
        }
        const auto &settings = frame.options;
        const bool temporal = frame.camera && frame.display == SceneDisplay::Lit && settings.temporalSmoothing &&
                              settings.distortion == 0 && settings.rain == 0;
        auto data = post_view_constants(frame);
        data.outputSize = {a_context.width(), a_context.height()};
        data.jitterDeltaUv = frame.sample.jitterDeltaUv;
        data.occlusionRadius = settings.occlusionRadius;
        data.reflectionDistance = settings.reflectionDistance;
        data.historyWeight = settings.historyWeight;
        if (temporal && (data.flags & 16u) != 0)
        {
            data.flags |= 32u | (frame.number % 2 == 0 ? 0u : 64u);
            if (frame.sample.canReproject && m_wroteHistory)
            {
                data.flags |= 128u;
            }
        }
        data.eye[3] = static_cast<float>(std::fmod(frame.seconds, 4096.0));
        data.exposure = {std::exp2(settings.exposureEv), settings.bloom, settings.lensDirt, settings.ambientOcclusion};
        data.film = {settings.distortion, settings.chromaticAberration, settings.filmGrain, settings.scanlines};
        data.lensWeather = {settings.rain, settings.reflections};
        data.flags |= (settings.toneMapping ? 1u : 0u) | (settings.autoExposure ? 2u : 0u) |
                      (settings.edgeSmoothing ? 4u : 0u);
        data.display = frame.display;
        data.vignette = frame.vignette ? settings.vignetteStrength : 0.0f;
        data.vignetteStart = settings.vignetteStart;

        auto result = a_context.set_graphics_pipeline(m_pipeline);
        if (result.has_value())
        {
            result = a_context.clear_depth(m_inputs->outputDepth, 1.0f);
        }
        if (result.has_value())
        {
            result = a_context.set_render_targets(m_inputs->output, m_inputs->outputDepth);
        }
        if (result.has_value())
        {
            result = a_context.set_viewport_scissor(a_context.width(), a_context.height());
        }
        if (result.has_value())
        {
            result = a_context.bind_texture2d(m_inputs->hdr, 0);
        }
        if (result.has_value())
        {
            result = a_context.bind_texture2d(m_inputs->depth, 1);
        }
        if (result.has_value())
        {
            result = a_context.bind_buffer_srv(m_inputs->exposure, 2);
        }
        if (result.has_value())
        {
            std::uint32_t parameter = 5;
            for (const auto texture : {m_inputs->motion, m_inputs->glow.back(), m_inputs->basis, m_inputs->indirect,
                                       m_inputs->bokeh})
            {
                result = a_context.bind_texture2d(texture, parameter++);
                if (!result.has_value())
                {
                    return result;
                }
            }
        }
        if (result.has_value())
        {
            result = a_context.set_root_constants(3, std::bit_cast<std::array<std::uint32_t, k_postWords>>(data));
        }
        if (!result.has_value())
        {
            return result;
        }

        // 同じ View で前回読取と今回書込を別領域にする。描画枠数によらず同一 Graphics Queue で直列化する
        auto &native = static_cast<DX12FrameGraphContext &>(a_context);
        auto &list = native.command_list();
        auto &storage = temporal ? m_history : m_empty;
        if (!storage)
        {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            if (FAILED(list.GetDevice(IID_PPV_ARGS(&device))))
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "PostProcess.device"});
            }
            const auto pixels = std::uint64_t{a_context.width()} * a_context.height();
            const auto bytes = temporal ? pixels * 16u : 8u;
            auto buffer = DX12GpuResource::create_buffer(*device.Get(), {bytes, GpuMemoryUsage::Default, true},
                temporal ? L"CueEngine Temporal History" : L"CueEngine Empty History");
            if (!buffer.has_value())
            {
                return Result<void>::failure(*buffer.try_error());
            }
            storage = buffer.take_value();
        }
        // Graph の再構築まで所有する。設定を OFF にした直後も、提出済みの枠が参照する履歴を解放しない
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = storage->resource();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        list.ResourceBarrier(1, &barrier);
        result = native.bind_external_graphics_uav(*storage, 4);
        if (result.has_value())
        {
            result = a_context.draw_instanced(3, 1);
        }
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list.ResourceBarrier(1, &barrier);
        if (result.has_value())
        {
            m_pendingHistory = (data.flags & 32u) != 0;
        }
        return result;
    }

  private:
    std::shared_ptr<PostInputs> m_inputs;
    PipelineStateHandle m_pipeline;
    std::unique_ptr<DX12GpuResource> m_history;
    std::unique_ptr<DX12GpuResource> m_empty;
    bool m_wroteHistory = false;
    bool m_pendingHistory = false;
};
} // namespace

/// @brief 計測と表示変換で同じ入力を共有する
Result<void> add_scene_post_process(FrameGraph &a_graph, bool a_secondary, std::function<ScenePostFrame()> a_snapshot)
{
    auto inputs = std::make_shared<PostInputs>();
    inputs->snapshot = std::move(a_snapshot);
    inputs->secondary = a_secondary;
    auto result = a_graph.add_pass(std::make_unique<MeasureExposure>(inputs));
    if (!result.has_value())
    {
        return result;
    }
    for (std::size_t stage = 0; stage < inputs->glow.size(); ++stage)
    {
        result = a_graph.add_pass(std::make_unique<BloomPass>(inputs, stage));
        if (!result.has_value())
        {
            return result;
        }
    }
    result = a_graph.add_pass(std::make_unique<BokehPrefilter>(inputs));
    if (!result.has_value())
    {
        return result;
    }
    return a_graph.add_pass(std::make_unique<ResolveSceneColor>(inputs));
}
} // namespace cue::dx12
