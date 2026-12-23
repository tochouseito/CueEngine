#include <Assets/AssetId.h>

#include <new>

#include <Assets/BuiltinMesh.h>
#include <Foundation/Uuid.h>

namespace cue
{
Result<AssetId> AssetId::parse(std::string_view a_text, AssetKind a_kind)
{
    using R = Result<AssetId>;
    if (a_kind != AssetKind::Texture && a_kind != AssetKind::Material && a_kind != AssetKind::Model &&
        a_kind != AssetKind::Scene && a_kind != AssetKind::Shader && a_kind != AssetKind::Prefab &&
        a_kind != AssetKind::Table && a_kind != AssetKind::Audio && a_kind != AssetKind::Effect &&
        a_kind != AssetKind::Font && a_kind != AssetKind::Video)
    {
        return R::failure({ErrorCategory::InvalidArgument, "AssetId.kind"});
    }
    if (is_builtin_mesh_id(a_text))
    {
        if (a_kind != AssetKind::Model)
            return R::failure({ErrorCategory::InvalidArgument, "AssetId.builtin_type"});
    }
    else if (!is_valid_uuid_text(a_text))
    {
        return R::failure({ErrorCategory::InvalidArgument, "AssetId.text"});
    }
    try
    {
        return R::success(AssetId(a_text, a_kind));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "AssetId.allocation"});
    }
}

const std::string &AssetId::text() const noexcept
{
    return m_text;
}

AssetKind AssetId::kind() const noexcept
{
    return m_kind;
}

bool AssetId::is_builtin() const noexcept
{
    return is_builtin_mesh_id(m_text);
}

AssetId::AssetId(std::string_view a_text, AssetKind a_kind) : m_text(a_text), m_kind(a_kind)
{
}
} // namespace cue
