// DX12MainFrameGraphTests.cpp の計測専用。通常の回帰試験では実行しない
#if defined(CUE_ENABLE_TRACYX)
struct UiMeasurement final
{
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queries;
    std::unique_ptr<cue::dx12::DX12GpuResource> timestamps;
    double cpuUs = 0;
    std::uint64_t written = 0;
};

/// @brief 実際の GameUi Pass だけを挟み、Graph の構築、Present、Fence 待機と画素取得を計測から外す
class TimedGameUi final : public cue::FrameGraphPass
{
  public:
    /// @brief Query はテストで GPU 完了まで保持する
    TimedGameUi(std::unique_ptr<cue::FrameGraphPass> a_pass, UiMeasurement &a_sample)
        : m_pass(std::move(a_pass)), m_sample(a_sample)
    {
    }
    const char *name() const noexcept override
    {
        return m_pass->name();
    }
    cue::QueueType type() const noexcept override
    {
        return m_pass->type();
    }
    cue::Result<void> setup(cue::FrameGraphBuilder &a_builder) override
    {
        return m_pass->setup(a_builder);
    }
    cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        return m_pass->describe_resources(a_builder);
    }
    cue::Result<void> execute(cue::FrameGraphContext &a_context) override
    {
        auto &native = static_cast<cue::dx12::DX12FrameGraphContext &>(a_context);
        auto *list = native.command_context().command_list();
        list->EndQuery(m_sample.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        const auto bytes = cue::traced_upload_bytes();
        const auto start = std::chrono::steady_clock::now();
        auto result = m_pass->execute(a_context);
        const auto end = std::chrono::steady_clock::now();
        m_sample.written = cue::traced_upload_bytes() - bytes;
        m_sample.cpuUs = std::chrono::duration<double, std::micro>(end - start).count();
        list->EndQuery(m_sample.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        list->ResolveQueryData(m_sample.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2,
                               m_sample.timestamps->resource(), 0);
        return result;
    }

  private:
    std::unique_ptr<cue::FrameGraphPass> m_pass;
    UiMeasurement &m_sample;
};
#endif

/// @brief 同じ UI の固定表示と毎フレームの変更を別プロセスで測り、最後の画面だけ比較用に保存する
bool benchmark_game_ui(const cue::dx12::DX12ResourceContext &a_resources, cue::dx12::DX12RenderDevice &a_device,
                       cue::dx12::DX12CommandPool &a_pool, cue::dx12::DX12SwapChain &a_swapChain, unsigned a_height,
                       bool a_dynamic)
{
#if !defined(CUE_ENABLE_TRACYX)
    std::fprintf(stderr, "Game UI benchmark requires CUE_ENABLE_TRACYX.\n");
    return false;
#else
    const unsigned width = a_height * 16 / 9;
    UiMeasurement sample;
    auto *queue = dynamic_cast<cue::dx12::DX12GpuCommandQueue *>(a_swapChain.graphics_queue());
    D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
    UINT64 frequency = 0;
    auto readback = cue::dx12::DX12GpuResource::create_buffer(*a_device.device(), {16, cue::GpuMemoryUsage::Readback});
    if (!readback.has_value() || !queue || FAILED(queue->command_queue()->GetTimestampFrequency(&frequency)) ||
        !frequency || FAILED(a_device.device()->CreateQueryHeap(&desc, IID_PPV_ARGS(&sample.queries))))
    {
        return false;
    }
    sample.timestamps = readback.take_value();
    using Kind = cue::GameUiKind;
    const cue::GameUiStyle style{
        {0.02f, 0.12f, 0.2f, 0.6f}, {0, 1, 1, 1}, {0.1f, 0.9f, 1, 1}, {1, 0.85f, 0.2f, 0.9f}, 2, 8, 5, 0.8f};
    std::vector<cue::GameUiWidget> widgets{
        {Kind::Button, {0.39f, 0.06f, 0.22f, 0.09f}, "作戦開始"},
        {Kind::Label, {0.02f, 0.02f, 0.3f, 0.08f}, "撃破数 1000"},
        {Kind::Label, {0.02f, 0.11f, 0.3f, 0.08f}, "目標まで 1000 m", 0, false, {}, style},
        {Kind::Bar, {0.02f, 0.2f, 0.3f, 0.02f}, {}, 0.5f},
        {Kind::Checkbox, {0.66f, 0.06f, 0.22f, 0.09f}, "追尾 ON", 1},
        {Kind::Slider, {0.66f, 0.17f, 0.22f, 0.08f}, "出力", 0.6f},
        {Kind::Button, {0.36f, 0.86f, 0.28f, 0.09f}, "照準・残弾 120", 0, false, {}, style}};
    auto shapes = hud_shapes(0);
    cue::dx12::GameUiStorage storage;
    bool measureStorage = false;
    cue::dx12::DX12MainFrameGraphConfig config;
    config.clearColor = {0.2f, 0.4f, 0.6f, 1};
    config.configure = [&](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle)
    {
        auto output = a_graph.begin_output();
        if (!output.has_value())
        {
            return output;
        }
        const auto view = a_graph.output_viewport();
        auto ui = cue::dx12::make_game_ui_pass(
            *a_device.device(), view.width ? "BackBuffer" : "FinalColorTexture",
            [&]() { return cue::dx12::GameUiView{widgets, 0, shapes, measureStorage ? &storage : nullptr}; },
            []() { return nullptr; }, view);
        return a_graph.add_pass(std::make_unique<TimedGameUi>(std::move(ui), sample));
    };
    auto result = cue::dx12::DX12MainFrameGraph::create(a_resources, a_swapChain, std::move(config));
    if (!result.has_value())
    {
        return false;
    }
    auto graph = result.take_value();
    if (!graph->resize(a_resources, width, a_height).has_value())
    {
        return false;
    }
    constexpr unsigned k_warm = 20, k_count = 100;
    for (unsigned i = 0; i < k_warm + k_count; ++i)
    {
        if (a_dynamic)
        {
            widgets[1].text = "撃破数 " + std::to_string(1000 + i);
            widgets[2].text = "目標まで " + std::to_string(2000 - i) + " m";
            widgets[3].fraction = float(i % 100) / 100;
            shapes = hud_shapes(float(i % 10) * 0.005f);
        }
        const unsigned slot = i % 2;
        auto acquired = a_pool.acquire(cue::QueueType::Graphics);
        if (!acquired.has_value())
        {
            return false;
        }
        auto command = acquired.take_value();
        if (!graph->record(slot, *command).has_value() || !command->close().has_value())
        {
            graph->discard_unsubmitted(slot);
            return false;
        }
        auto submit = a_pool.submit(*queue, *command);
        if (!submit.has_value())
        {
            graph->discard_unsubmitted(slot);
            return false;
        }
        std::shared_ptr<cue::ICommandCompletion> done(submit.take_value());
        std::array<UINT64, 2> ticks{};
        if (!graph->mark_submitted(slot, done).has_value() || !done->wait().has_value() ||
            !sample.timestamps->read(0, std::as_writable_bytes(std::span{ticks})).has_value() || ticks[1] < ticks[0] ||
            !a_swapChain.present().has_value())
        {
            return false;
        }
        std::printf("sample,%u,%.4f,%.4f,%llu\n", i, sample.cpuUs, (ticks[1] - ticks[0]) * 1e6 / frequency,
                    static_cast<unsigned long long>(sample.written));
    }
    PROCESS_MEMORY_COUNTERS ram{};
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
    DXGI_QUERY_VIDEO_MEMORY_INFO vram{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &ram, sizeof(ram)) ||
        FAILED(a_device.adapter()->QueryInterface(IID_PPV_ARGS(&adapter))) ||
        FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vram)))
    {
        return false;
    }
    measureStorage = true;
    const bool captured = check_resized_pixels(
        a_device, *graph, a_swapChain, a_pool, width, a_height, 0, false,
        [&](std::span<const std::byte> a_bytes, unsigned a_pitch)
        {
            std::ofstream file("GameUi.rgba", std::ios::binary);
            for (unsigned y = 0; y < a_height; ++y)
            {
                file.write(reinterpret_cast<const char *>(a_bytes.data() + y * a_pitch), width * 4);
            }
            return file.good();
        });
    std::printf("memory,%llu,%llu,%llu,%llu\n", static_cast<unsigned long long>(ram.WorkingSetSize), vram.CurrentUsage,
                storage.cpuPixels, storage.uploadAllocation);
    return captured && graph->shutdown().has_value();
#endif
}
