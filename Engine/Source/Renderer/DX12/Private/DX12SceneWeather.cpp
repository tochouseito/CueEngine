#include "DX12SceneWeather.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <numbers>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12GpuResource.h>
#include <Hlsl/WeatherLayout.hlsli>
#include <Math/Projection.h>

namespace cue::dx12
{
namespace
{
constexpr float k_radians = std::numbers::pi_v<float> / 180.0f;
constexpr std::uint32_t k_waveSize = CUE_WEATHER_WAVE_SIDE;
static_assert(k_waveSize == 64, "The wave FFT uses six bit reversal");
constexpr std::uint32_t k_volumeCells = CUE_WEATHER_FOG_WIDTH * CUE_WEATHER_FOG_HEIGHT * CUE_WEATHER_FOG_DEPTH;
constexpr std::uint32_t k_skyTexels = 6 * CUE_WEATHER_SKY_SIDE * CUE_WEATHER_SKY_SIDE;
constexpr std::uint32_t k_groupSize = CUE_WEATHER_GROUP_SIDE;
static_assert(CUE_WEATHER_SKY_SIDE > 0 && CUE_WEATHER_FOG_WIDTH > 0 && CUE_WEATHER_FOG_HEIGHT > 0 &&
              CUE_WEATHER_FOG_DEPTH > 0 && k_groupSize > 0);

/// @brief 最大の View 用領域を保ったまま、現在の品質で必要な部分だけを Dispatch する
[[nodiscard]] constexpr std::uint32_t weather_groups(std::uint32_t a_fogSize, std::uint32_t a_quality) noexcept
{
    constexpr std::uint32_t k_side = CUE_WEATHER_SKY_SIDE;
    const auto extent = CUE_WEATHER_GRID((std::max)(a_fogSize, k_side), a_quality);
    return (extent + k_groupSize - 1) / k_groupSize;
}
static_assert(CUE_WEATHER_GRID(65u, 0) == 33u && CUE_WEATHER_GRID(65u, 1) == 65u);

constexpr std::size_t k_fogLights = 32;
using vector4 = std::array<float, 4>;

/// @brief 方位は -Z から +X へ正回転とし、光源と Shader に同じ向きを渡す
[[nodiscard]] math::float3 sun_position(const ScenePostProcess &a_settings) noexcept
{
    // 太陽と月、方向ライトは同一の軌道を参照する。南中時刻の前後でも方位が反転する
    const float angle = (a_settings.weather.useSolarClock ? (a_settings.weather.solarHour - 6.0f) * 15.0f
                                                         : a_settings.sunElevation) * k_radians;
    const float azimuth = a_settings.weather.sunAzimuth * k_radians;
    return {std::cos(angle) * std::sin(azimuth), std::sin(angle), -std::cos(angle) * std::cos(azimuth)};
}

struct FogLight final
{
    vector4 position;
    vector4 energy;
    vector4 cone;
};

// SceneWeather.hlsl の StructuredBuffer と共有する。行列は行ベクトル規約
struct WeatherData final
{
    math::float4x4 relativeFromClip;
    math::float4x4 clipFromRelative;
    math::float4x4 previousClip;
    math::float4x4 rainClip;
    vector4 eyeTime;
    vector4 extent;
    vector4 sun;
    vector4 sky;
    vector4 cloud;
    vector4 wind;
    vector4 rainTile;
    vector4 sea;
    vector4 fog;
    vector4 fogColor;
    vector4 fogRange;
    vector4 effects;
    vector4 previousEye;
    vector4 temporal;
    vector4 localFog;
    std::array<FogLight, k_fogLights + k_maxRenderDirectionalLights + 1> lights;
};
static_assert(sizeof(WeatherData) == (16 + 15 + 3 * (k_fogLights + k_maxRenderDirectionalLights + 1)) *
                                    sizeof(vector4));

/// @brief 視線積分の回数を一定に保つため、視点が影響範囲に近い局所光から選ぶ
void gather_lights(WeatherData &a_data, const SceneRenderSnapshot &a_scene, math::float3 a_eye)
{
    std::size_t count = 0;
    for (const auto &sun : a_scene.directionalLights)
    {
        const auto &d = sun.direction;
        const auto &c = sun.color;
        a_data.lights[count++] = {{-d.x, -d.y, -d.z, 0}, {c.x, c.y, c.z, sun.intensity}, {0, 0, 0, -2}};
    }
    struct Local final
    {
        float distance;
        FogLight light;
    };
    std::array<Local, k_fogLights> nearest{};
    std::size_t used = 0;
    const auto closer = [](const Local &a, const Local &b) { return a.distance < b.distance; };
    const auto append = [&](const auto &a_light, vector4 a_cone, float a_inner)
    {
        const auto p = a_light.position;
        const auto color = a_light.color;
        const auto delta = p - a_eye;
        const float distance = std::sqrt(math::dot(delta, delta)) - a_light.range;
        if (distance > a_data.fogRange[1] || a_light.intensity <= 0 ||
            (used == nearest.size() && distance >= nearest.front().distance))
        {
            return;
        }
        if (used == nearest.size())
        {
            std::pop_heap(nearest.begin(), nearest.end(), closer);
            --used;
        }
        nearest[used++] = {distance, {{p.x, p.y, p.z, a_light.range},
            {color.x * a_light.intensity, color.y * a_light.intensity, color.z * a_light.intensity, a_inner}, a_cone}};
        std::push_heap(nearest.begin(), nearest.begin() + used, closer);
    };
    for (const auto &light : a_scene.pointLights)
    {
        append(light, {0, 0, 0, -2}, 1);
    }
    for (const auto &light : a_scene.spotLights)
    {
        const auto d = light.direction;
        append(light, {d.x, d.y, d.z, light.cosOuterAngle}, light.cosInnerAngle);
    }
    for (std::size_t i = 0; i < used; ++i)
    {
        a_data.lights[count++] = nearest[i].light;
    }
    a_data.extent[3] = static_cast<float>(count);
}

enum class Stage
{
    Atmosphere,
    Spectrum,
    Inverse,
    Ocean,
    Copy,
    Composite,
    Rain
};

struct WeatherView final
{
    std::function<WeatherFrame(std::uint32_t)> read;
    bool secondary = false;
    FrameGraphResourceHandle parameters;
    FrameGraphResourceHandle atlas;
    FrameGraphResourceHandle hdr;
    FrameGraphResourceHandle depth;
    FrameGraphResourceHandle basis;
    FrameGraphResourceHandle share;
    FrameGraphResourceHandle motion;
    FrameGraphResourceHandle source;
    FrameGraphResourceHandle atmosphere;
    FrameGraphResourceHandle rows;
    FrameGraphResourceHandle waves;
    bool active = false;
    bool ocean = false;
    bool rain = false;
    bool composite = false;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t drops = 0;
    bool submitted = false;
    bool pending = false;
    std::uint64_t lastFrame = 0;
    double lastTime = 0;
    math::float4x4 lastProjection{};
    vector4 lastEye{};
    math::float3 lastAxis{};
    ScenePostProcess lastSettings{};
    std::uint32_t writeIndex = 0;
};

/// @brief View ごとの設定と投影を一度だけ転送する。Upload は描画枠の完了まで再利用しない
class WeatherPrepare final : public FrameGraphPass
{
  public:
    /// @brief 後段が参照する Handle の所有者を共有する
    explicit WeatherPrepare(std::shared_ptr<WeatherView> a_view) : m_view(std::move(a_view)) {}

    /// @brief 記録対象を区別する
    const char *name() const noexcept override
    {
        return m_view->secondary ? "Secondary.Weather.Prepare" : "Scene.Weather.Prepare";
    }

    /// @brief 後続の Compute と描画を同じ Queue で並べる
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief 補助面は本体の Mesh Pass と同じものを使用する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto &view = *m_view;
        const auto get = [&](FrameGraphResourceHandle &a_target, const char *a_main, const char *a_game)
        {
            auto found = a_builder.get_texture(view.secondary ? a_game : a_main);
            if (!found.has_value())
            {
                return false;
            }
            a_target = found.take_value();
            return true;
        };
        if (!get(view.hdr, "Scene.Hdr", "Secondary.Hdr") ||
            !get(view.depth, "SceneDepth", "SecondaryViewDepth") ||
            !get(view.motion, "Scene.Motion", "Secondary.Motion") ||
            !get(view.basis, "Scene.PostSurface", "Secondary.PostSurface") ||
            !get(view.share, "Scene.IndirectShare", "Secondary.IndirectShare") ||
            !get(view.atlas, "Scene.Shadows.Atlas", "Scene.Shadows.Atlas"))
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Weather.targets"});
        }
        auto buffer = a_builder.create_transient_buffer(std::string(name()) + ".Settings", {sizeof(WeatherData)}, false);
        if (!buffer.has_value())
        {
            return Result<void>::failure(*buffer.try_error());
        }
        view.parameters = buffer.take_value();
        return Result<void>::success();
    }

    /// @brief 設定が確定してから空や波の計算を始める
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        // 雨の投影行列は深度 Atlas の描画時に決定する。CPU 側の読み取り順も依存に含める
        auto shadows = a_builder.use(m_view->atlas, FrameGraphAccess::Read, FrameGraphResourceState::PixelShaderRead);
        if (!shadows.has_value())
        {
            return shadows;
        }
        return a_builder.use(m_view->parameters, FrameGraphAccess::Write, FrameGraphResourceState::CopyDestination);
    }

    /// @brief 破棄された Command の次回に未提出の履歴を読ませない
    void on_frame_submitted(std::uint32_t) noexcept override
    {
        m_view->submitted = m_view->pending;
        m_view->pending = false;
    }

    /// @brief 静止画面や設定の切替時は天候の履歴を破棄する
    Result<void> execute(FrameGraphContext &a_context) override
    {
        auto &v = *m_view;
        const auto frame = v.read(a_context.frame_index());
        const auto &post = frame.settings;
        const auto &w = post.weather;
        v.composite = post.proceduralSky || post.fogDensity > 0 || w.localFogDensity > 0 || w.rainfall > 0 ||
                      post.flare > 0 || post.lightShafts > 0;
        v.ocean = w.ocean;
        v.rain = w.rainfall > 0;
        v.active = frame.camera && frame.scene && frame.sample.display == SceneDisplay::Lit && (v.composite || v.ocean);
        v.pending = false;
        if (!v.active)
        {
            return Result<void>::success();
        }
        auto basis = frame.camera->view;
        const auto offset = basis.values[3];
        basis.values[3] = {0, 0, 0, 1};
        const auto inverse = math::inverse(basis);
        const auto project = math::inverse(frame.sample.projection);
        if (!inverse.has_value() || !project.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Weather.projection"});
        }
        const auto origin = math::transform_direction(math::float3{-offset[0], -offset[1], -offset[2]},
                                                       *inverse.try_value());
        if (!origin.has_value())
        {
            return Result<void>::failure(*origin.try_error());
        }
        const auto eye = *origin.try_value();
        const auto sun = sun_position(post);
        const auto velocity = rain_direction(w);
        WeatherData data{};
        data.relativeFromClip = *project.try_value() * *inverse.try_value();
        data.clipFromRelative = basis * frame.sample.projection;
        data.previousClip = v.lastProjection;
        data.rainClip = frame.rain.projection;
        data.eyeTime = {eye.x, eye.y, eye.z, static_cast<float>(std::fmod(frame.seconds, 65536.0))};
        data.extent = {float(frame.sample.width), float(frame.sample.height), float(w.quality), 0};
        data.sun = {sun.x, sun.y, sun.z, w.sunPower};
        data.sky = {w.moonPower, w.haze, w.groundAlbedo, w.starPower};
        data.cloud = {w.cloudBase, w.cloudDepth, post.cloudCover, w.starCutoff};
        data.wind = {velocity.x, velocity.z, w.rainfall, -velocity.y};
        data.rainTile = {float(frame.rain.x), float(frame.rain.y), float(frame.rain.size), w.splash};
        data.sea = {w.seaLevel, w.waves, w.foam, w.wetness};
        data.fog = {post.fogDensity, post.fogFalloff, w.fogBase, w.minimumFog};
        data.fogColor = {w.fogRed, w.fogGreen, w.fogBlue, w.scattering};
        data.fogRange = {w.fogStart, w.fogEnd, float(w.fogMode), post.proceduralSky ? 1.0f : 0.0f};
        data.effects = {post.flare, post.lightShafts, w.ocean ? 1.0f : 0.0f, frame.camera->farClip};
        data.previousEye = v.lastEye;
        const auto dt = frame.seconds - v.lastTime;
        // テレポートや視線方向が大きく変わった直後には、前の雲や霧を持ち越さない
        const auto delta = eye - math::float3{v.lastEye[0], v.lastEye[1], v.lastEye[2]};
        const auto &forward = frame.camera->view.values;
        const math::float3 axis{forward[0][2], forward[1][2], forward[2][2]};
        const bool continuous = math::dot(delta, delta) <= 25.0f && math::dot(axis, v.lastAxis) > 0.85f &&
                                v.submitted && !frame.reset && frame.number == v.lastFrame + 1 &&
                                v.lastSettings == post && v.width == frame.sample.width &&
                                v.height == frame.sample.height && dt >= 0 && dt <= 0.25;
        v.writeIndex ^= 1;
        data.temporal = {float(v.writeIndex), continuous ? 1.0f : 0.0f, float(dt), w.localFogDensity};
        data.localFog = {w.localFogX, w.localFogY, w.localFogZ, w.localFogRadius};
        v.submitted = false;
        v.width = frame.sample.width;
        v.height = frame.sample.height;
        v.drops = static_cast<std::uint32_t>(std::ceil(w.rainfall * 16384));
        if ((post.fogDensity > 0 || w.localFogDensity > 0) && w.fogMode != 0)
        {
            gather_lights(data, *frame.scene, eye);
        }
        auto &native = static_cast<DX12FrameGraphContext &>(a_context);
        const auto slot = a_context.frame_index();
        if (m_uploads.size() <= slot)
        {
            m_uploads.resize(slot + 1);
        }
        auto &upload = m_uploads[slot];
        if (!upload)
        {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            if (FAILED(native.command_list().GetDevice(IID_PPV_ARGS(&device))))
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Weather.device"});
            }
            auto buffer = DX12GpuResource::create_buffer(*device.Get(), {sizeof(data), GpuMemoryUsage::Upload},
                                                          L"CueEngine Weather Settings");
            if (!buffer.has_value())
            {
                return Result<void>::failure(*buffer.try_error());
            }
            upload = buffer.take_value();
        }
        auto written = upload->write(0, std::as_bytes(std::span{&data, 1}));
        if (!written.has_value())
        {
            return written;
        }
        v.lastProjection = frame.sample.viewProjection;
        v.lastEye = data.eyeTime;
        v.lastAxis = axis;
        v.lastFrame = frame.number;
        v.lastTime = frame.seconds;
        v.lastSettings = post;
        v.pending = true;
        return native.copy_upload_buffer(*upload, v.parameters, sizeof(data));
    }

  private:
    std::shared_ptr<WeatherView> m_view;
    std::vector<std::unique_ptr<DX12GpuResource>> m_uploads;
};

/// @brief 一つの表から依存宣言・Root Signature・実行時の束縛を作る
class WeatherPass final : public FrameGraphPass
{
  public:
    /// @brief 風と時刻は共通でも、投影と可視範囲は View ごとに独立する
    WeatherPass(std::shared_ptr<WeatherView> a_view, Stage a_stage, const char *a_name, const char *a_entry)
        : m_view(std::move(a_view)), m_stage(a_stage),
          m_name(std::string(m_view->secondary ? "Secondary.Weather." : "Scene.Weather.") + a_name), m_entry(a_entry)
    {
    }

    /// @brief 計測とフレームグラフに同じ名前を使う
    const char *name() const noexcept override { return m_name.c_str(); }

    /// @brief 前回の履歴と次回の読み取りを Graphics Queue 内で直列化する
    QueueType type() const noexcept override { return QueueType::Graphics; }

    /// @brief 計算用の Buffer と描画用の PSO を段階別に用意する
    Result<void> setup(FrameGraphBuilder &a_builder) override
    {
        auto &v = *m_view;
        m_inputs.clear();
        m_history.reset();
        v.submitted = false;
        if (m_stage == Stage::Copy)
        {
            auto desc = a_builder.texture_desc(v.hdr);
            if (!desc.has_value())
            {
                return Result<void>::failure(*desc.try_error());
            }
            auto copy = desc.take_value();
            copy.isRenderTarget = false;
            copy.isShaderReadable = true;
            auto source = a_builder.create_transient_texture2d(m_name + ".Source", copy);
            if (!source.has_value())
            {
                return Result<void>::failure(*source.try_error());
            }
            v.source = source.take_value();
            return Result<void>::success();
        }
        const bool compute = is_compute();
        m_inputs.push_back({v.parameters, 0});
        if (m_stage == Stage::Inverse)
        {
            m_inputs.push_back({v.rows, 2});
        }
        if (m_stage == Stage::Ocean)
        {
            m_inputs.push_back({v.atmosphere, 1});
            m_inputs.push_back({v.waves, 2});
        }
        if (m_stage == Stage::Composite)
        {
            m_inputs.push_back({v.atmosphere, 1});
            m_inputs.push_back({v.source, 3, true});
            m_inputs.push_back({v.depth, 4, true});
            m_inputs.push_back({v.basis, 5, true});
        }
        if (m_stage == Stage::Composite || m_stage == Stage::Rain)
        {
            m_inputs.push_back({v.atlas, 6, true});
        }
        RootSignatureDesc root;
        root.name = m_name + ".Root";
        for (const auto &input : m_inputs)
        {
            root.parameters.push_back({input.texture ? RootParameterType::SrvTable : RootParameterType::ShaderResource,
                input.texture && m_stage != Stage::Rain ? ShaderVisibility::Pixel : ShaderVisibility::All, input.slot});
        }
        if (compute)
        {
            const bool sky = m_stage == Stage::Atmosphere;
            const auto cells = sky ? k_skyTexels + k_volumeCells : k_waveSize * k_waveSize;
            auto buffer = a_builder.create_transient_buffer(m_name + ".Data",
                {sizeof(vector4) * cells, GpuMemoryUsage::Default, true}, false);
            if (!buffer.has_value())
            {
                return Result<void>::failure(*buffer.try_error());
            }
            m_output = buffer.take_value();
            if (sky)
            {
                v.atmosphere = m_output;
            }
            else if (m_stage == Stage::Spectrum)
            {
                v.rows = m_output;
            }
            else
            {
                v.waves = m_output;
            }
            root.parameters.push_back({RootParameterType::UnorderedAccess, ShaderVisibility::All, 0});
            if (sky)
            {
                root.parameters.push_back({RootParameterType::UnorderedAccess, ShaderVisibility::All, 1});
            }
        }
        auto signature = a_builder.create_root_signature(std::move(root));
        if (!signature.has_value())
        {
            return Result<void>::failure(*signature.try_error());
        }
        auto shader = a_builder.create_shader_blob({m_name + (compute ? ".CS" : ".PS"),
            "Hlsl/SceneWeather.hlsl", m_entry, compute ? ShaderStage::Compute : ShaderStage::Pixel});
        if (!shader.has_value())
        {
            return Result<void>::failure(*shader.try_error());
        }
        if (compute)
        {
            auto state = a_builder.create_compute_pipeline({m_name, signature.take_value(), shader.take_value()});
            if (!state.has_value())
            {
                return Result<void>::failure(*state.try_error());
            }
            m_pipeline = state.take_value();
            return Result<void>::success();
        }
        const bool rain = m_stage == Stage::Rain;
        auto vertex = a_builder.create_shader_blob({m_name + ".VS",
            rain ? "Hlsl/SceneWeather.hlsl" : "Hlsl/FullscreenTriangle.hlsl",
            rain ? "vs_rain" : "vs_main", ShaderStage::Vertex});
        if (!vertex.has_value())
        {
            return Result<void>::failure(*vertex.try_error());
        }
        GraphicsPipelineStateDesc pipeline;
        pipeline.name = m_name;
        pipeline.rootSignature = signature.take_value();
        pipeline.vertexShader = vertex.take_value();
        pipeline.pixelShader = shader.take_value();
        pipeline.renderTargetFormat = GpuTextureFormat::Rgba16Float;
        pipeline.isDepthEnabled = rain || m_stage == Stage::Ocean;
        pipeline.isDepthWriteEnabled = m_stage == Stage::Ocean;
        pipeline.isAlphaBlendEnabled = rain;
        if (m_stage == Stage::Ocean)
        {
            pipeline.additionalRenderTargetFormats = {GpuTextureFormat::Rgba16Float, GpuTextureFormat::Rgba16Float,
                                                      GpuTextureFormat::Rgba8Unorm};
        }
        auto state = a_builder.create_graphics_pipeline(std::move(pipeline));
        if (!state.has_value())
        {
            return Result<void>::failure(*state.try_error());
        }
        m_pipeline = state.take_value();
        return Result<void>::success();
    }

    /// @brief IFFT の行と列を別 Pass にして UAV 書込から SRV 読取へ遷移させる
    Result<void> describe_resources(FrameGraphBuilder &a_builder) override
    {
        using state = FrameGraphResourceState;
        using access = FrameGraphAccess;
        const auto &v = *m_view;
        if (m_stage == Stage::Copy)
        {
            auto result = a_builder.use(v.hdr, access::Read, state::CopySource);
            if (!result.has_value())
            {
                return result;
            }
            return a_builder.use(v.source, access::Write, state::CopyDestination);
        }
        for (const auto &input : m_inputs)
        {
            auto read = a_builder.use(input.handle, access::Read,
                input.texture && m_stage != Stage::Rain ? state::PixelShaderRead : (is_compute() ? state::NonPixelShaderRead : state::ShaderRead));
            if (!read.has_value())
            {
                return read;
            }
        }
        if (is_compute())
        {
            return a_builder.use(m_output, access::Write, state::UnorderedAccess);
        }
        if (m_stage == Stage::Ocean)
        {
            for (const auto target : {v.motion, v.basis, v.share})
            {
                auto surface = a_builder.use(target, access::Write, state::RenderTarget);
                if (!surface.has_value())
                {
                    return surface;
                }
            }
        }
        if (m_stage != Stage::Composite)
        {
            auto depth = a_builder.use(v.depth, access::Write, state::DepthWrite);
            if (!depth.has_value())
            {
                return depth;
            }
        }
        return a_builder.use(v.hdr, access::Write, state::RenderTarget);
    }

    /// @brief 非表示・診断表示では後続の処理も含めて全てスキップする
    Result<void> execute(FrameGraphContext &a_context) override
    {
        const auto &v = *m_view;
        if (!v.active || (m_stage == Stage::Rain && !v.rain) ||
            ((m_stage == Stage::Copy || m_stage == Stage::Composite) && !v.composite) ||
            ((m_stage == Stage::Ocean || m_stage == Stage::Spectrum || m_stage == Stage::Inverse) && !v.ocean))
        {
            return Result<void>::success();
        }
        if (m_stage == Stage::Copy)
        {
            return a_context.copy_texture2d(v.hdr, v.source);
        }
        auto result = is_compute() ? a_context.set_compute_pipeline(m_pipeline)
                                   : a_context.set_graphics_pipeline(m_pipeline);
        if (!result.has_value())
        {
            return result;
        }
        std::uint32_t index = 0;
        for (const auto &input : m_inputs)
        {
            result = input.texture ? a_context.bind_texture2d(input.handle, index)
                                   : a_context.bind_buffer_srv(input.handle, index);
            if (!result.has_value())
            {
                return result;
            }
            ++index;
        }
        if (is_compute())
        {
            result = a_context.bind_buffer_uav(m_output, index);
            if (!result.has_value())
            {
                return result;
            }
            if (m_stage == Stage::Atmosphere)
            {
                return dispatch_atmosphere(a_context, index + 1);
            }
            return a_context.dispatch(k_waveSize, 1, 1);
        }
        if (m_stage == Stage::Ocean)
        {
            result = a_context.set_render_targets(std::array{v.hdr, v.motion, v.basis, v.share}, v.depth);
        }
        else
        {
            result = m_stage == Stage::Rain ? a_context.set_render_targets(v.hdr, v.depth)
                                            : a_context.set_render_target(v.hdr);
        }
        if (result.has_value())
        {
            result = a_context.set_viewport_scissor(v.width, v.height);
        }
        if (!result.has_value())
        {
            return result;
        }
        return m_stage == Stage::Rain ? a_context.draw_instanced(6, v.drops) : a_context.draw_instanced(3, 1);
    }

  private:
    struct Input final
    {
        FrameGraphResourceHandle handle;
        std::uint32_t slot;
        bool texture = false;
    };

    /// @brief 大気とスペクトルの 2 軸だけは Compute を使用する
    [[nodiscard]] bool is_compute() const noexcept
    {
        return m_stage == Stage::Atmosphere || m_stage == Stage::Spectrum || m_stage == Stage::Inverse;
    }

    /// @brief 同じ履歴を別の GPU 枠でも使うため、Graph が破棄されるまで 2 面を保持する
    Result<void> dispatch_atmosphere(FrameGraphContext &a_context, std::uint32_t a_slot)
    {
        auto &native = static_cast<DX12FrameGraphContext &>(a_context);
        auto &list = native.command_list();
        if (!m_history)
        {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            if (FAILED(list.GetDevice(IID_PPV_ARGS(&device))))
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Weather.history_device"});
            }
            constexpr auto bytes = 2 * sizeof(vector4) * (k_skyTexels + k_volumeCells);
            auto buffer = DX12GpuResource::create_buffer(*device.Get(), {bytes, GpuMemoryUsage::Default, true},
                m_view->secondary ? L"CueEngine Secondary Weather History" : L"CueEngine Scene Weather History");
            if (!buffer.has_value())
            {
                return Result<void>::failure(*buffer.try_error());
            }
            m_history = buffer.take_value();
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = m_history->resource();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        list.ResourceBarrier(1, &barrier);
        auto result = native.bind_external_buffer_uav(*m_history, a_slot);
        if (result.has_value())
        {
            // 6 面の空と視錐台の列を別々のグループで計算する
            const auto quality = m_view->lastSettings.weather.quality;
            result = a_context.dispatch(weather_groups(CUE_WEATHER_FOG_WIDTH, quality),
                                        weather_groups(CUE_WEATHER_FOG_HEIGHT, quality), 7);
        }
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list.ResourceBarrier(1, &barrier);
        return result;
    }

    std::shared_ptr<WeatherView> m_view;
    Stage m_stage;
    std::string m_name;
    const char *m_entry;
    std::vector<Input> m_inputs;
    FrameGraphResourceHandle m_output;
    PipelineStateHandle m_pipeline;
    std::unique_ptr<DX12GpuResource> m_history;
};
} // namespace

math::float3 rain_direction(const SceneWeather &a_weather) noexcept
{
    const float azimuth = a_weather.windAzimuth * k_radians;
    return {a_weather.windSpeed * std::cos(azimuth), -14.0f, a_weather.windSpeed * std::sin(azimuth)};
}

RenderDirectionalLight celestial_light(const ScenePostProcess &a_settings) noexcept
{
    const auto sun = sun_position(a_settings);
    const bool day = sun.y >= 0;
    const float strength = day ? a_settings.weather.sunPower : a_settings.weather.moonPower;
    const auto color = day ? math::float3{1, 0.96f, 0.87f} : math::float3{0.55f, 0.7f, 1};
    return {day ? math::float3{-sun.x, -sun.y, -sun.z} : sun,
            strength * std::clamp(std::abs(sun.y) * 8.0f, 0.0f, 1.0f), color, 0};
}

Result<void> add_scene_weather(FrameGraph &a_graph, bool a_secondary,
                               std::function<WeatherFrame(std::uint32_t)> a_read)
{
    auto view = std::make_shared<WeatherView>();
    view->read = std::move(a_read);
    view->secondary = a_secondary;
    auto added = a_graph.add_pass(std::make_unique<WeatherPrepare>(view));
    struct Step final
    {
        Stage stage;
        const char *name;
        const char *entry;
    };
    constexpr Step steps[] = {
        {Stage::Atmosphere, "Atmosphere", "cs_atmosphere"},
        {Stage::Spectrum, "WaveRows", "cs_rows"},
        {Stage::Inverse, "WaveColumns", "cs_columns"},
        {Stage::Ocean, "Ocean", "ps_ocean"},
        {Stage::Copy, "Copy", ""},
        {Stage::Composite, "Composite", "ps_weather"},
        {Stage::Rain, "Rain", "ps_rain"}};
    for (const auto &step : steps)
    {
        if (!added.has_value())
        {
            return added;
        }
        added = a_graph.add_pass(std::make_unique<WeatherPass>(view, step.stage, step.name, step.entry));
    }
    return added;
}
} // namespace cue::dx12
