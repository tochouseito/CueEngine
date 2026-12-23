#include <ModelImport/AnimationRetarget.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <memory>
#include <new>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <Assets/AssetCatalog.h>
#include <Assets/AssetId.h>
#include <Assets/ModelAsset.h>
#include <Platform/FileSystem.h>
#include <RenderData/AnimationPlayback.h>

namespace cue
{
namespace
{
constexpr std::string_view k_generatedPrefix = "Retarget/";
constexpr std::size_t k_maxProfileBytes = 1024 * 1024;

/// @brief プロファイルと Cook 用モデルを同じ場所で管理する
[[nodiscard]] Result<Path> profile_path(const ModelAsset &a_target)
{
    return Path::create(std::string(a_target.source.utf8()) + ".cueretarget");
}

/// @brief 空の名前・行区切り・対応表に重複する名前を拒否する
[[nodiscard]] bool valid_binding(const std::string &a_name)
{
    return !a_name.empty() && a_name.find_first_of("\r\n\t") == std::string::npos &&
           a_name.find('\0') == std::string::npos;
}

/// @brief 同名の骨が複数あれば並び順に依存せず、名前の重複として扱う
[[nodiscard]] std::optional<std::size_t> unique_joint(const SkinnedMeshData &a_skin, std::string_view a_name)
{
    std::optional<std::size_t> found;
    for (std::size_t index = 0; index < a_skin.joints.size(); ++index)
    {
        if (a_skin.joints[index].name == a_name)
        {
            if (found)
            {
                return {};
            }
            found = index;
        }
    }
    return found;
}

/// @brief 保管データから参照元を解決し、同じ計算を手動生成と自動再取り込みの両方で使う
[[nodiscard]] Result<void> apply_profile(IFileSystem &a_files, const AssetCatalog &a_catalog,
    const ModelAsset &a_target, MeshData &a_mesh, const AnimationRetarget &a_profile)
{
    if (!a_mesh.skin() || a_profile.sourceModel == a_target.assetId)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.target"});
    }
    auto source = a_catalog.model(a_profile.sourceModel);
    if (!source.has_value())
    {
        return Result<void>::failure(*source.try_error());
    }
    auto data = read_model_asset(a_files, (*source.try_value())->source);
    if (!data.has_value())
    {
        return Result<void>::failure(*data.try_error());
    }
    if (!data.try_value()->mesh.skin())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.source_skin"});
    }
    auto clips = retarget_animation(*data.try_value()->mesh.skin(), *a_mesh.skin(), a_profile);
    if (!clips.has_value())
    {
        return Result<void>::failure(*clips.try_error());
    }
    return a_mesh.replace_animation_clips(clips.take_value());
}

/// @brief 数値はロケールに依存せず、再読込時に元の浮動小数点値へ戻る長さで保存する
void append_float(std::string &a_text, float a_value)
{
    char buffer[64]{};
    const auto end = std::to_chars(buffer, buffer + sizeof(buffer), a_value).ptr;
    a_text.append(buffer, end);
    a_text.push_back('\n');
}
} // namespace

Result<std::vector<AnimationClipDesc>> retarget_animation(const SkinnedMeshData &a_source,
    const SkinnedMeshData &a_target, const AnimationRetarget &a_profile)
{
    using result = Result<std::vector<AnimationClipDesc>>;
    if (a_profile.joints.empty() || a_profile.joints.size() > k_maxAnimationMaskJoints ||
        a_source.clips.empty() || !(a_profile.translationScale > 0.0f && a_profile.translationScale <= 1000.0f) ||
        !math::is_finite(a_profile.axisDegrees))
    {
        return result::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.settings"});
    }
    try
    {
        const auto rotation = math::rotation_euler_xyz(a_profile.axisDegrees * math::degrees_to_radians(1.0f));
        if (!rotation.has_value())
        {
            return result::failure(*rotation.try_error());
        }
        std::vector<std::optional<std::size_t>> mapping(a_target.joints.size());
        std::set<std::size_t> used;
        for (const auto &pair : a_profile.joints)
        {
            const auto from = unique_joint(a_source, pair.source);
            const auto to = unique_joint(a_target, pair.target);
            if (!valid_binding(pair.source) || !valid_binding(pair.target) || !from || !to)
            {
                return result::failure({ErrorCategory::InvalidArgument,
                                        "AnimationRetarget.missing_or_ambiguous:" + pair.source + "/" + pair.target});
            }
            if (mapping[*to] || !used.insert(*from).second)
            {
                return result::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.duplicate_joint"});
            }
            mapping[*to] = *from;
        }
        // 補助骨を飛ばす対応を許可しつつ、腕と脚のように親子が逆転する誤設定を診断する
        const auto ancestor = [](const SkinnedMeshData &a_skin, std::size_t a_index, const auto &a_match)
        {
            while (a_index < a_skin.joints.size())
            {
                const auto parent = a_skin.joints[a_index].parent;
                if (parent < 0 || static_cast<std::size_t>(parent) >= a_index)
                {
                    break;
                }
                a_index = static_cast<std::size_t>(parent);
                if (a_match(a_index))
                {
                    return std::optional<std::size_t>{a_index};
                }
            }
            return std::optional<std::size_t>{};
        };
        std::vector<AnimationClipDesc> clips;
        for (const auto &clip : a_target.clips)
        {
            if (!clip.name.starts_with(k_generatedPrefix))
            {
                clips.push_back(clip);
            }
        }
        for (const auto &clip : a_source.clips)
        {
            if (clip.name.starts_with(k_generatedPrefix))
            {
                continue;
            }
            if (clip.tracks.size() != a_source.joints.size())
            {
                return result::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.track_count"});
            }
            AnimationClipDesc generated{std::string(k_generatedPrefix) + clip.name, clip.durationSeconds,
                                        std::vector<AnimationTrackDesc>(a_target.joints.size())};
            for (std::size_t index = 0; index < mapping.size(); ++index)
            {
                if (!mapping[index])
                {
                    continue;
                }
                const auto from = *mapping[index];
                const auto parent = ancestor(a_target, index, [&](auto a_index) { return mapping[a_index].has_value(); });
                const auto sourceParent = ancestor(a_source, from, [&](auto a_index) { return used.contains(a_index); });
                if ((parent ? mapping[*parent] : std::nullopt) != sourceParent)
                {
                    return result::failure({ErrorCategory::InvalidArgument,
                                            "AnimationRetarget.hierarchy:" + a_target.joints[index].name});
                }
                auto &output = generated.tracks[index];
                output = clip.tracks[from];
                const auto &source = a_source.joints[from].restPose;
                const auto &target = a_target.joints[index].restPose;
                const auto axes = *rotation.try_value();
                const auto move = [&](math::float3 a_vector)
                {
                    return math::rotate(axes, a_vector * a_profile.translationScale);
                };
                for (auto &key : output.translations)
                {
                    auto offset = move(key.value - source.position);
                    if (!offset.has_value())
                    {
                        return result::failure(*offset.try_error());
                    }
                    key.value = target.position + *offset.try_value();
                }
                for (auto &pair : output.translationCurve.tangents)
                {
                    auto in = move(pair.incoming);
                    auto out = move(pair.outgoing);
                    if (!in.has_value() || !out.has_value())
                    {
                        return result::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.translation_tangent"});
                    }
                    pair = {*in.try_value(), *out.try_value()};
                }
                // 回転差を対象の基準軸に移す。三次曲線の微分は向きだけを変え、正規化しない
                const auto prefix = target.rotation * axes * math::conjugate(source.rotation);
                const auto turn = [&](math::floatQuaternion a_value)
                {
                    return prefix * a_value * math::conjugate(axes);
                };
                for (auto &key : output.rotations)
                {
                    auto value = math::normalize(turn(key.value));
                    if (!value.has_value())
                    {
                        return result::failure(*value.try_error());
                    }
                    key.value = *value.try_value();
                }
                for (auto &pair : output.rotationCurve.tangents)
                {
                    pair = {turn(pair.incoming), turn(pair.outgoing)};
                }
                for (std::size_t axis = 0; axis < 3 && !output.scales.empty(); ++axis)
                {
                    if (source.scale[axis] == 0.0f)
                    {
                        return result::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.zero_scale"});
                    }
                    const auto factor = target.scale[axis] / source.scale[axis];
                    for (auto &key : output.scales)
                    {
                        key.value[axis] *= factor;
                    }
                    for (auto &pair : output.scaleCurve.tangents)
                    {
                        pair.incoming[axis] *= factor;
                        pair.outgoing[axis] *= factor;
                    }
                }
            }
            clips.push_back(std::move(generated));
        }
        if (clips.empty() || !clips.back().name.starts_with(k_generatedPrefix))
        {
            return result::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.no_source_clip"});
        }
        return result::success(std::move(clips));
    }
    catch (const std::bad_alloc &)
    {
        return result::failure({ErrorCategory::PlatformFailure, "AnimationRetarget.allocation"});
    }
}

Result<std::optional<AnimationRetarget>> load_animation_retarget(IFileSystem &a_files, const ModelAsset &a_target)
{
    using result = Result<std::optional<AnimationRetarget>>;
    auto path = profile_path(a_target);
    if (!path.has_value())
    {
        return result::failure(*path.try_error());
    }
    auto exists = a_files.exists(*path.try_value());
    if (!exists.has_value())
    {
        return result::failure(*exists.try_error());
    }
    if (!*exists.try_value())
    {
        return result::success(std::nullopt);
    }
    auto bytes = a_files.read_all(*path.try_value(), k_maxProfileBytes);
    if (!bytes.has_value())
    {
        return result::failure(*bytes.try_error());
    }
    std::string_view text(reinterpret_cast<const char *>(bytes.try_value()->data()), bytes.try_value()->size());
    const auto line = [&]()
    {
        const auto end = text.find('\n');
        const auto value = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        return value.ends_with('\r') ? value.substr(0, value.size() - 1) : value;
    };
    const auto number = [&](float &a_value)
    {
        const auto value = line();
        if (value.empty())
        {
            return false;
        }
        const auto end = value.data() + value.size();
        const auto parsed = std::from_chars(value.data(), end, a_value);
        return parsed.ec == std::errc{} && parsed.ptr == end && std::isfinite(a_value);
    };
    AnimationRetarget profile;
    if (line() != "CueRetarget1")
    {
        return result::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.version"});
    }
    profile.sourceModel = line();
    if (!AssetId::parse(profile.sourceModel, AssetKind::Model).has_value() ||
        !number(profile.translationScale) || !number(profile.axisDegrees.x) ||
        !number(profile.axisDegrees.y) || !number(profile.axisDegrees.z))
    {
        return result::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.header"});
    }
    while (!text.empty())
    {
        const auto pair = line();
        const auto separator = pair.find('\t');
        if (separator == std::string_view::npos || profile.joints.size() >= k_maxAnimationMaskJoints)
        {
            return result::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.binding"});
        }
        profile.joints.push_back({std::string(pair.substr(0, separator)), std::string(pair.substr(separator + 1))});
    }
    return result::success(std::move(profile));
}

Result<void> restore_retargeted_animation(IFileSystem &a_files, const AssetCatalog &a_catalog,
                                          const ModelAsset &a_target, MeshData &a_mesh)
{
    auto profile = load_animation_retarget(a_files, a_target);
    if (!profile.has_value())
    {
        return Result<void>::failure(*profile.try_error());
    }
    if (!*profile.try_value())
    {
        return Result<void>::success();
    }
    return apply_profile(a_files, a_catalog, a_target, a_mesh, **profile.try_value());
}

Result<void> save_animation_retarget(IFileSystem &a_files, const AssetCatalog &a_catalog,
                                     const ModelAsset &a_target, const AnimationRetarget &a_profile)
{
    using result = Result<void>;
    auto target = read_model_asset(a_files, a_target.source);
    if (!target.has_value())
    {
        return result::failure(*target.try_error());
    }
    auto &data = *target.try_value();
    auto prepared = apply_profile(a_files, a_catalog, a_target, data.mesh, a_profile);
    if (!prepared.has_value())
    {
        return prepared;
    }
    auto encoded = encode_model_asset(data.asset, data.mesh);
    if (!encoded.has_value())
    {
        return result::failure(*encoded.try_error());
    }
    std::string text = "CueRetarget1\n" + a_profile.sourceModel + "\n";
    append_float(text, a_profile.translationScale);
    append_float(text, a_profile.axisDegrees.x);
    append_float(text, a_profile.axisDegrees.y);
    append_float(text, a_profile.axisDegrees.z);
    for (const auto &pair : a_profile.joints)
    {
        text += pair.source + "\t" + pair.target + "\n";
    }
    if (text.size() > k_maxProfileBytes)
    {
        return result::failure({ErrorCategory::InvalidArgument, "AnimationRetarget.profile_size"});
    }
    auto path = profile_path(a_target);
    if (!path.has_value())
    {
        return result::failure(*path.try_error());
    }
    auto exists = a_files.exists(*path.try_value());
    if (!exists.has_value())
    {
        return result::failure(*exists.try_error());
    }
    std::vector<std::byte> backup;
    if (*exists.try_value())
    {
        auto original = a_files.read_all(*path.try_value(), k_maxProfileBytes);
        if (!original.has_value())
        {
            return result::failure(*original.try_error());
        }
        backup = original.take_value();
    }
    auto saved = a_files.replace_file(*path.try_value(), std::as_bytes(std::span(text)));
    if (!saved.has_value())
    {
        return result::failure(*saved.try_error());
    }
    auto published = a_files.replace_file(a_target.source, *encoded.try_value());
    if (!published.has_value())
    {
        auto error = *published.try_error();
        const bool restored = *exists.try_value() ? a_files.replace_file(*path.try_value(), backup).has_value()
                                                 : a_files.remove(*path.try_value()).has_value();
        if (!restored)
        {
            error.operation += "/AnimationRetarget.restore";
        }
        return result::failure(std::move(error));
    }
    return result::success();
}
} // namespace cue
