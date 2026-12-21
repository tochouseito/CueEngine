#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <Foundation/Result.h>

namespace cue
{
/// @brief Backend が報告する Graphics 機能レベル、Shader Model などのバージョン
struct GraphicsVersion final
{
    std::uint32_t major = 0;
    std::uint32_t minor = 0;
};

/// @brief Adapter のドライバーから取得できる診断用バージョン
struct GraphicsDriverVersion final
{
    std::uint16_t major = 0;
    std::uint16_t minor = 0;
    std::uint16_t build = 0;
    std::uint16_t revision = 0;
};

/// @brief 選択した Adapter の初期設定と診断に利用する所有情報
/// 任意値の空は取得不能を表す。機能が非対応と判明した場合は false を返す
struct RenderDeviceInfo final
{
    std::string adapterName;
    GraphicsVersion featureLevel;
    std::uint32_t nodeCount = 0;
    // OS が報告する容量。実行中の使用上限は query_memory_budget で別に取得する
    std::uint64_t dedicatedVideoMemoryBytes = 0;
    std::uint64_t sharedSystemMemoryBytes = 0;
    std::optional<GraphicsDriverVersion> driverVersion;
    std::optional<GraphicsVersion> shaderModel;
    std::optional<std::uint32_t> resourceBindingTier;
    // 複数 Node のある Adapter では Node 0 のメモリ構成を返す
    std::optional<bool> isUnifiedMemory;
    std::optional<bool> hasRayTracing;
    std::optional<bool> hasMeshShaders;
    std::optional<bool> hasEnhancedBarriers;
    std::optional<std::uint32_t> shadingRateTier;
    std::optional<std::uint32_t> shadingRateTileSize;
    std::optional<std::uint32_t> renderPassTier;
    // Inline RayQuery には DXR 1.1 と Shader Model 6.5 の両方が必要
    std::optional<bool> hasInlineRayTracing;
};

/// @brief GPU がアクセスするメモリの区分。統合メモリ構成では Local がシステムメモリを指す
enum class VideoMemorySegment
{
    Local,
    NonLocal,
};

/// @brief この Process に対して OS が現在報告する GPU メモリ情報
struct VideoMemoryBudget final
{
    std::uint64_t budgetBytes = 0;
    std::uint64_t currentUsageBytes = 0;
    std::uint64_t availableForReservationBytes = 0;
    std::uint64_t currentReservationBytes = 0;
};

/// @brief Renderer Backend が所有する GPU Device の共通契約
///
/// 呼出側が所有し、利用者より長く生存させる。呼出側で生成と破棄を同期する
/// Backend 固有の Device や Adapter は派生クラスで取得する
class IRenderDevice
{
public:
    /// @brief 派生 Device を基底 Pointer から安全に破棄する
    virtual ~IRenderDevice() = default;

    IRenderDevice(const IRenderDevice&) = delete;
    IRenderDevice& operator=(const IRenderDevice&) = delete;

    /// @brief 選択した Adapter が Software 実装か返す
    [[nodiscard]] virtual bool is_software_adapter() const noexcept = 0;

    /// @brief 選択 Adapter と有効な Device の機能を所有値で返す
    /// 任意 Thread から呼べる。名前や基本情報が取得できない場合は Error を返す
    [[nodiscard]] virtual Result<RenderDeviceInfo> query_info() const = 0;

    /// @brief 指定 Node の使用量と予算を問い合わせ時点の所有値で返す
    /// 任意 Thread から呼べる。問い合わせ不能は Error、当該区分の実容量がゼロなら成功値として返す
    [[nodiscard]] virtual Result<VideoMemoryBudget> query_memory_budget(VideoMemorySegment a_segment,
                                                                        std::uint32_t a_nodeIndex = 0) const = 0;

protected:
    /// @brief Backend 固有の生成経路からだけ基底契約を構築する
    IRenderDevice() = default;
};
} // namespace cue
