#pragma once

#include <cstdint>
#include <span>

#include <Math/Vector2.h>
#include <Math/Vector3.h>

namespace cue
{
/// @brief Index の要素幅。値は Mesh 内の頂点番号であり Byte Offset ではない
enum class MeshIndexFormat
{
    Uint16,
    Uint32,
};

/// @brief 検証済みの三角形列を転送中だけ借りる。元の所有者の変更・移動・破棄で失効する
class MeshUploadView final
{
  public:
    /// @brief Index 列に対応する頂点属性。未指定の属性は空
    [[nodiscard]] auto positions() const noexcept
    {
        return m_positions;
    }
    /// @brief 頂点と同じ順序の法線
    [[nodiscard]] auto normals() const noexcept
    {
        return m_normals;
    }
    /// @brief 第 1 UV 列
    [[nodiscard]] auto uv0() const noexcept
    {
        return m_uv0;
    }
    /// @brief 16 bit 以外では空
    [[nodiscard]] auto indices16() const noexcept
    {
        return m_indices16;
    }
    /// @brief 32 bit 以外では空
    [[nodiscard]] auto indices32() const noexcept
    {
        return m_indices32;
    }
    /// @brief 空でない Index 列の要素幅を使う
    [[nodiscard]] MeshIndexFormat index_format() const noexcept
    {
        return m_indices16.empty() ? MeshIndexFormat::Uint32 : MeshIndexFormat::Uint16;
    }
    /// @brief 転送前に検証済みの要素数を返す
    [[nodiscard]] std::uint32_t index_count() const noexcept
    {
        return static_cast<std::uint32_t>(m_indices16.size() + m_indices32.size());
    }

  private:
    friend class MeshData;
    /// @brief 検証を経ていない任意の配列からは直接生成させない
    MeshUploadView(std::span<const math::float3> a_positions, std::span<const math::float3> a_normals,
                   std::span<const math::float2> a_uv0, std::span<const std::uint16_t> a_indices16,
                   std::span<const std::uint32_t> a_indices32) noexcept
        : m_positions(a_positions), m_normals(a_normals), m_uv0(a_uv0), m_indices16(a_indices16),
          m_indices32(a_indices32)
    {
    }

    std::span<const math::float3> m_positions;
    std::span<const math::float3> m_normals;
    std::span<const math::float2> m_uv0;
    std::span<const std::uint16_t> m_indices16;
    std::span<const std::uint32_t> m_indices32;
};
} // namespace cue
