#include "GlbSource.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#include <assimp/GltfMaterial.h>
#include <assimp/Importer.hpp>
#include <assimp/MemoryIOWrapper.h>
#include <assimp/commonMetaData.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <Assets/TextureData.h>
#include <Foundation/Utf8.h>

namespace cue::detail
{
namespace
{
constexpr std::string_view k_inputName = "CueModel.glb";
constexpr auto k_glbMagic = 0x46546c67u;
constexpr auto k_jsonChunk = 0x4e4f534au;
constexpr auto k_binaryChunk = 0x004e4942u;
constexpr std::size_t k_headerBytes = 12;
constexpr std::size_t k_chunkHeaderBytes = 8;
constexpr std::uint64_t k_maxDecodedPngBytes = 64u * 1024u * 1024u;

/// @brief GLB の固定幅 Header を Host の Byte Order に依存せず読む
std::uint32_t read_little_u32(std::span<const std::byte> a_bytes) noexcept
{
    return std::to_integer<std::uint32_t>(a_bytes[0]) | (std::to_integer<std::uint32_t>(a_bytes[1]) << 8) |
           (std::to_integer<std::uint32_t>(a_bytes[2]) << 16) | (std::to_integer<std::uint32_t>(a_bytes[3]) << 24);
}

/// @brief PNG の固定幅 Header を Host の Byte Order に依存せず読む
std::uint32_t read_big_u32(std::span<const std::byte> a_bytes) noexcept
{
    return (std::to_integer<std::uint32_t>(a_bytes[0]) << 24) | (std::to_integer<std::uint32_t>(a_bytes[1]) << 16) |
           (std::to_integer<std::uint32_t>(a_bytes[2]) << 8) | std::to_integer<std::uint32_t>(a_bytes[3]);
}

/// @brief 読み込む前に GLB 2.0 と Chunk 境界を検証し、未知 Chunk は既知 Chunk の順序に含めない
bool has_valid_glb_layout(std::span<const std::byte> a_bytes) noexcept
{
    if (a_bytes.size() < k_headerBytes + k_chunkHeaderBytes || read_little_u32(a_bytes) != k_glbMagic ||
        read_little_u32(a_bytes.subspan(4)) != 2 || read_little_u32(a_bytes.subspan(8)) != a_bytes.size())
    {
        return false;
    }
    auto chunks = a_bytes.subspan(k_headerBytes);
    if (read_little_u32(chunks.subspan(4)) != k_jsonChunk || read_little_u32(chunks) == 0)
    {
        return false;
    }
    bool hasJson = false;
    bool hasBinary = false;
    while (chunks.size() >= k_chunkHeaderBytes)
    {
        const auto size = read_little_u32(chunks);
        const auto type = read_little_u32(chunks.subspan(4));
        if (size > chunks.size() - k_chunkHeaderBytes || size % 4 != 0 || (type == k_jsonChunk && hasJson) ||
            (type == k_binaryChunk && hasBinary))
        {
            return false;
        }
        hasJson |= type == k_jsonChunk;
        hasBinary |= type == k_binaryChunk;
        chunks = chunks.subspan(k_chunkHeaderBytes + size);
    }
    return chunks.empty();
}

/// @brief GLB JSON の部分文字列を借りる。Assimp と別に必要な Skin の Node 番号だけを読む
class JsonView final
{
  public:
    explicit JsonView(std::string_view a_input) noexcept : m_input(a_input)
    {
    }

    bool consume(char a_character) noexcept
    {
        skip_whitespace();
        if (m_input.empty() || m_input.front() != a_character)
        {
            return false;
        }
        m_input.remove_prefix(1);
        return true;
    }

    /// @brief 文字列を飛ばし、配列と Object の対応する閉じ括弧までを一つの値として扱う
    std::string_view value() noexcept
    {
        skip_whitespace();
        const auto start = m_input;
        std::array<char, 64> delimiters{};
        std::size_t depth = 0;
        while (!m_input.empty())
        {
            const auto character = m_input.front();
            if (character == '"')
            {
                m_input.remove_prefix(1);
                if (!skip_string())
                {
                    return {};
                }
            }
            else if (character == '[' || character == '{')
            {
                if (depth == delimiters.size())
                {
                    return {};
                }
                delimiters[depth++] = character == '[' ? ']' : '}';
                m_input.remove_prefix(1);
            }
            else if (depth == 0 && std::string_view(",]}: \t\r\n").find(character) != std::string_view::npos)
            {
                break;
            }
            else
            {
                m_input.remove_prefix(1);
                if (character == ']' || character == '}')
                {
                    if (delimiters[--depth] != character)
                    {
                        return {};
                    }
                    if (depth == 0)
                    {
                        break;
                    }
                }
            }
            if (depth == 0 && character == '"')
            {
                break;
            }
        }
        return depth == 0 ? start.substr(0, start.size() - m_input.size()) : std::string_view{};
    }

    bool empty() noexcept
    {
        skip_whitespace();
        return m_input.empty();
    }

  private:
    void skip_whitespace() noexcept
    {
        const auto first = m_input.find_first_not_of(" \t\n\r");
        m_input.remove_prefix(first == std::string_view::npos ? m_input.size() : first);
    }

    bool skip_string() noexcept
    {
        while (!m_input.empty())
        {
            const auto character = m_input.front();
            m_input.remove_prefix(1);
            if (character == '"')
            {
                return true;
            }
            if (character == '\\' && !m_input.empty())
            {
                m_input.remove_prefix(1);
            }
        }
        return false;
    }

    std::string_view m_input;
};

/// @brief 予約キーと Enum の ASCII 文字は JSON の Unicode Escape でも照合する
bool json_equals(std::string_view a_token, std::string_view a_text) noexcept
{
    if (a_token.size() < 2 || !a_token.starts_with('"') || !a_token.ends_with('"'))
    {
        return false;
    }
    a_token = a_token.substr(1, a_token.size() - 2);
    for (const auto character : a_text)
    {
        if (a_token.starts_with(character))
        {
            a_token.remove_prefix(1);
            continue;
        }
        if (a_token.size() < 6 || !a_token.starts_with("\\u"))
        {
            return false;
        }
        unsigned int code = 0;
        const auto end = a_token.data() + 6;
        const auto converted = std::from_chars(a_token.data() + 2, end, code, 16);
        if (converted.ec != std::errc{} || converted.ptr != end || code != static_cast<unsigned char>(character))
        {
            return false;
        }
        a_token.remove_prefix(6);
    }
    return a_token.empty();
}

/// @brief Object の直接の Member を探す。Image の URI など、無関係な値は確保しない
std::string_view json_member(std::string_view a_object, std::string_view a_name) noexcept
{
    JsonView view(a_object);
    if (!view.consume('{'))
    {
        return {};
    }
    do
    {
        const auto name = view.value();
        if (name.empty() || !view.consume(':'))
        {
            return {};
        }
        const auto value = view.value();
        if (json_equals(name, a_name))
        {
            return value;
        }
    } while (view.consume(','));
    return {};
}

/// @brief 配列を入力の順に列挙し、呼出側が拒否した値では直ちに停止する
template <class Visit> bool visit_json_array(std::string_view a_array, Visit a_visit)
{
    JsonView view(a_array);
    if (!view.consume('['))
    {
        return false;
    }
    if (view.consume(']'))
    {
        return view.empty();
    }
    do
    {
        const auto value = view.value();
        if (value.empty() || !a_visit(value))
        {
            return false;
        }
    } while (view.consume(','));
    return view.consume(']') && view.empty();
}

std::optional<std::uint32_t> json_index(std::string_view a_token) noexcept
{
    if (a_token.empty())
    {
        return std::nullopt;
    }
    std::uint32_t index = 0;
    const auto end = a_token.data() + a_token.size();
    const auto converted = std::from_chars(a_token.data(), end, index);
    return converted.ec == std::errc{} && converted.ptr == end ? std::optional(index) : std::nullopt;
}

bool json_indices(std::string_view a_array, std::vector<std::uint32_t> &a_indices)
{
    return visit_json_array(a_array, [&](std::string_view a_value)
    {
        const auto index = json_index(a_value);
        if (!index)
        {
            return false;
        }
        a_indices.push_back(*index);
        return true;
    });
}

/// @brief TRS の省略時は元の既定値を保持し、指定された成分の数と有限値を検証する
bool json_components(std::string_view a_array, std::span<float> a_values)
{
    if (a_array.empty())
    {
        return true;
    }
    std::size_t index = 0;
    return visit_json_array(a_array, [&](std::string_view a_value)
    {
        if (index == a_values.size())
        {
            return false;
        }
        const auto end = a_value.data() + a_value.size();
        auto &value = a_values[index++];
        const auto converted = std::from_chars(a_value.data(), end, value);
        return converted.ec == std::errc{} && converted.ptr == end && std::isfinite(value);
    }) && index == a_values.size();
}

/// @brief 行列化の前に Quaternion を単位化し、元 File の符号付き Scale と回転を維持する
bool read_skin_node(std::string_view a_node, GlbSkinNode &a_output)
{
    const auto children = json_member(a_node, "children");
    if (!children.empty() && !json_indices(children, a_output.children))
    {
        return false;
    }
    const auto translation = json_member(a_node, "translation");
    const auto rotation = json_member(a_node, "rotation");
    const auto scale = json_member(a_node, "scale");
    if (!json_member(a_node, "matrix").empty())
    {
        return translation.empty() && rotation.empty() && scale.empty();
    }
    std::array<float, 3> position{};
    std::array<float, 4> orientation{0.0f, 0.0f, 0.0f, 1.0f};
    std::array<float, 3> size{1.0f, 1.0f, 1.0f};
    if (!json_components(translation, position) || !json_components(rotation, orientation) ||
        !json_components(scale, size))
    {
        return false;
    }
    const auto unit = math::normalize(math::floatQuaternion{orientation[0], orientation[1], orientation[2], orientation[3]});
    if (!unit.has_value())
    {
        return false;
    }
    a_output.restPose = math::floatTransform{{position[0], position[1], position[2]}, *unit.try_value(),
                                             {size[0], size[1], size[2]}};
    return true;
}

/// @brief GLB の BIN Chunk 内だけから、補間用の密な FLOAT Accessor を読む
struct GlbAnimationData final
{
    std::span<const std::byte> binary;
    std::vector<std::string_view> accessors;
    std::vector<std::string_view> views;

    /// @brief JSON Token は import の間だけ借りる
    bool initialize(std::string_view a_json, std::span<const std::byte> a_binary)
    {
        binary = a_binary;
        return visit_json_array(json_member(a_json, "bufferViews"), [&](std::string_view a_view)
        {
            views.push_back(a_view);
            return true;
        }) && visit_json_array(json_member(a_json, "accessors"), [&](std::string_view a_accessor)
        {
            accessors.push_back(a_accessor);
            return true;
        });
    }

    /// @brief 各要素の幅と Offset を検証し、参照範囲だけを返す
    [[nodiscard]] std::span<const std::byte> read(std::optional<std::uint32_t> a_index,
                                                  std::string_view a_type, std::size_t a_width) const
    {
        if (!a_index || *a_index >= accessors.size())
        {
            return {};
        }
        const auto accessor = accessors[*a_index];
        const auto viewId = json_index(json_member(accessor, "bufferView"));
        const auto count = json_index(json_member(accessor, "count"));
        if (!viewId || *viewId >= views.size() || !count || !*count ||
            !json_equals(json_member(accessor, "type"), a_type) ||
            json_index(json_member(accessor, "componentType")) != 5126 ||
            !json_member(accessor, "sparse").empty())
        {
            return {};
        }
        const auto view = views[*viewId];
        const auto length = json_index(json_member(view, "byteLength"));
        const auto offset = [](std::string_view a_item)
        {
            const auto token = json_member(a_item, "byteOffset");
            return token.empty() ? std::optional<std::uint32_t>(0) : json_index(token);
        };
        const auto start = offset(view);
        const auto position = offset(accessor);
        if (!start || !position || !length || *start % 4 != 0 || *position % 4 != 0 ||
            json_index(json_member(view, "buffer")) != 0 || !json_member(view, "byteStride").empty() ||
            *start > binary.size() || *length > binary.size() - *start || *position > *length ||
            *count > (*length - *position) / a_width)
        {
            return {};
        }
        return binary.subspan(std::size_t{*start} + *position, std::size_t{*count} * a_width);
    }
};

/// @brief 接線は微分値をそのまま保持し、Quaternion の中心値だけを正規化する
template <typename T>
bool read_custom_keys(const GlbAnimationData &a_data, std::string_view a_sampler, AnimationInterpolation a_method,
                      std::vector<AnimationKey<T>> &a_keys, AnimationCurve<T> &a_curve)
{
    constexpr bool k_rotation = std::is_same_v<T, math::floatQuaternion>;
    constexpr auto k_width = (k_rotation ? 4u : 3u) * sizeof(float);
    auto input = a_data.read(json_index(json_member(a_sampler, "input")), "SCALAR", sizeof(float));
    auto output = a_data.read(json_index(json_member(a_sampler, "output")), k_rotation ? "VEC4" : "VEC3", k_width);
    const auto count = input.size() / sizeof(float);
    const bool isCubic = a_method == AnimationInterpolation::CubicSpline;
    if (count == 0 || (isCubic && count < 2) || output.size() / k_width != count * (isCubic ? 3 : 1) || !a_keys.empty())
    {
        return false;
    }
    const auto scalar = [](std::span<const std::byte> &a_bytes)
    {
        const auto value = std::bit_cast<float>(read_little_u32(a_bytes));
        a_bytes = a_bytes.subspan(sizeof(float));
        return value;
    };
    const auto readValue = [&]()
    {
        T value{};
        value.x = scalar(output);
        value.y = scalar(output);
        value.z = scalar(output);
        if constexpr (k_rotation)
        {
            value.w = scalar(output);
        }
        return value;
    };
    a_curve.interpolation = a_method;
    a_keys.reserve(count);
    if (isCubic)
    {
        a_curve.tangents.reserve(count);
    }
    while (!input.empty())
    {
        const auto time = scalar(input);
        const auto incoming = isCubic ? readValue() : T{};
        auto value = readValue();
        if (!std::isfinite(time) || time < 0.0f || (!a_keys.empty() && time <= a_keys.back().timeSeconds) ||
            !math::is_finite(value))
        {
            return false;
        }
        if constexpr (k_rotation)
        {
            auto unit = math::normalize(value);
            if (!unit.has_value())
            {
                return false;
            }
            value = unit.take_value();
        }
        a_keys.push_back({time, value});
        if (isCubic)
        {
            a_curve.tangents.push_back({incoming, readValue()});
        }
    }
    return a_curve.is_valid(a_keys.size());
}

/// @brief Assimp の線形補間経路を保ち、STEP / CUBICSPLINE の元 Key を Node と属性で対応付ける
bool read_animation_curves(std::string_view a_json, std::string_view a_animation,
                           std::span<const std::byte> a_binary, GlbAnimationData &a_data, GlbSkinSource &a_skin)
{
    std::vector<std::string_view> samplers;
    if (!visit_json_array(json_member(a_animation, "samplers"), [&](std::string_view a_sampler)
    {
        samplers.push_back(a_sampler);
        const auto method = json_member(a_sampler, "interpolation");
        return method.empty() || json_equals(method, "LINEAR") || json_equals(method, "STEP") ||
               json_equals(method, "CUBICSPLINE");
    }) || samplers.empty())
    {
        return false;
    }
    auto &curves = a_skin.curves.emplace_back();
    return visit_json_array(json_member(a_animation, "channels"), [&](std::string_view a_channel)
    {
        const auto id = json_index(json_member(a_channel, "sampler"));
        if (!id || *id >= samplers.size())
        {
            return false;
        }
        const auto sampler = samplers[*id];
        const auto method = json_member(sampler, "interpolation");
        if (method.empty() || json_equals(method, "LINEAR"))
        {
            return true;
        }
        if (a_data.accessors.empty() && !a_data.initialize(a_json, a_binary))
        {
            return false;
        }
        const auto mode = json_equals(method, "STEP") ? AnimationInterpolation::Step
                                                       : AnimationInterpolation::CubicSpline;
        const auto target = json_member(a_channel, "target");
        const auto node = json_index(json_member(target, "node"));
        if (!node || *node >= a_skin.nodes.size())
        {
            return false;
        }
        const auto path = json_member(target, "path");
        auto &track = curves[*node];
        if (json_equals(path, "translation"))
        {
            return read_custom_keys(a_data, sampler, mode, track.translations, track.translationCurve);
        }
        if (json_equals(path, "rotation"))
        {
            return read_custom_keys(a_data, sampler, mode, track.rotations, track.rotationCurve);
        }
        return json_equals(path, "scale") && read_custom_keys(a_data, sampler, mode, track.scales, track.scaleCurve);
    });
}

/// @brief Assimp が Joint 数の行列を読む前に、逆バインド Accessor の型と件数を確認する
bool has_inverse_bind_accessor(std::string_view a_json, std::uint32_t a_accessor, std::size_t a_jointCount)
{
    std::size_t index = 0;
    bool valid = false;
    return visit_json_array(json_member(a_json, "accessors"), [&](std::string_view a_entry)
    {
        if (index++ == a_accessor)
        {
            constexpr std::uint32_t k_componentFloat = 5126;
            valid = json_equals(json_member(a_entry, "type"), "MAT4") &&
                    json_index(json_member(a_entry, "componentType")) == k_componentFloat &&
                    json_index(json_member(a_entry, "count")).value_or(0) >= a_jointCount;
        }
        return true;
    }) && valid;
}

/// @brief 1 Skin の関節番号と Scene の順序を保存し、Assimp が表現を失う補間方式を先に検出する
Result<GlbSkinSource> read_skin_source(std::string_view a_json, std::span<const std::byte> a_binary)
{
    using SkinResult = Result<GlbSkinSource>;
    const auto fail = [](const char *a_operation)
    { return SkinResult::failure({ErrorCategory::InvalidArgument, a_operation}); };
    GlbSkinSource source;
    const auto skins = json_member(a_json, "skins");
    if (skins.empty())
    {
        return SkinResult::success(std::move(source));
    }
    std::size_t skinCount = 0;
    std::optional<std::uint32_t> inverseBindAccessor;
    if (!visit_json_array(skins, [&](std::string_view a_skin)
    {
        // Assimp 6.0.4 はこの任意 Accessor が無い Skin を読み込めない
        inverseBindAccessor = json_index(json_member(a_skin, "inverseBindMatrices"));
        return ++skinCount == 1 && inverseBindAccessor &&
               json_indices(json_member(a_skin, "joints"), source.joints) && !source.joints.empty();
    }))
    {
        return fail("GlbSource.skin_layout");
    }
    if (skinCount == 0)
    {
        return SkinResult::success(std::move(source));
    }
    if (!has_inverse_bind_accessor(a_json, *inverseBindAccessor, source.joints.size()))
    {
        return fail("GlbSource.skin_inverse_bind_accessor");
    }
    const auto scene = json_member(a_json, "scene");
    const auto active = scene.empty() ? std::optional<std::uint32_t>(0) : json_index(scene);
    std::size_t sceneIndex = 0;
    if (!active || !visit_json_array(json_member(a_json, "scenes"), [&](std::string_view a_scene)
    {
        return sceneIndex++ != *active || json_indices(json_member(a_scene, "nodes"), source.roots);
    }) || source.roots.empty())
    {
        return fail("GlbSource.skin_scene_roots");
    }
    if (!visit_json_array(json_member(a_json, "nodes"), [&](std::string_view a_node)
    {
        return read_skin_node(a_node, source.nodes.emplace_back());
    }))
    {
        return fail("GlbSource.skin_nodes");
    }
    GlbAnimationData data;
    if (!visit_json_array(json_member(a_json, "animations"), [&](std::string_view a_animation)
    {
        return read_animation_curves(a_json, a_animation, a_binary, data, source);
    }) || source.curves.empty())
    {
        return fail("GlbSource.skin_animation_keys");
    }
    return SkinResult::success(std::move(source));
}

/// @brief Assimp が開く仮想 File を単一の GLB に絞り、外部参照を OS の FileSystem へ渡さない
class GlbInput final : public Assimp::IOSystem
{
  public:
    /// @brief Asset の Byte 列を Assimp の読み込み中だけ借りる
    explicit GlbInput(std::span<const std::byte> a_bytes) noexcept : m_bytes(a_bytes)
    {
    }

    /// @brief Assimp が既定 Importer や外部依存を探すときも、入力 GLB だけを公開する
    bool Exists(const char *a_path) const override
    {
        return a_path && a_path == k_inputName && !m_bytes.empty();
    }

    /// @brief 仮想 Path に使う区切りを固定する
    char getOsSeparator() const override
    {
        return '/';
    }

    /// @brief Read 専用 Stream の所有を Assimp へ移す。GLB 以外を要求した事実も保持する
    Assimp::IOStream *Open(const char *a_path, const char *a_mode) override
    {
        if (!Exists(a_path))
        {
            m_hasExternalRead = true;
            return nullptr;
        }
        if (!a_mode || (std::string_view(a_mode) != "rb" && std::string_view(a_mode) != "r"))
        {
            return nullptr;
        }
        return std::make_unique<Assimp::MemoryIOStream>(reinterpret_cast<const std::uint8_t *>(m_bytes.data()),
                                                        m_bytes.size()).release();
    }

    /// @brief Assimp から Stream の所有を受け取り、通常の解放経路と同じ寿命にする
    void Close(Assimp::IOStream *a_stream) override
    {
        const std::unique_ptr<Assimp::IOStream> stream(a_stream);
    }

    /// @brief Scene の所有だけを Importer に残し、呼出側の Byte 列への借用を外す
    bool finish() noexcept
    {
        m_bytes = {};
        return !m_hasExternalRead;
    }

  private:
    std::span<const std::byte> m_bytes;
    bool m_hasExternalRead = false;
};

/// @brief Assimp の表示名を固定長 Buffer に取得し、Slot の突合中に余分な動的確保を行わない
aiString material_name(const aiMaterial &a_material)
{
    aiString name;
    if (a_material.Get(AI_MATKEY_NAME, name) != AI_SUCCESS)
    {
        return {};
    }
    return name;
}

/// @brief PNG の主要 Chunk と寸法を確認し、Texture Decoder へ渡せる範囲に限定する
bool has_valid_png_layout(std::span<const std::byte> a_png) noexcept
{
    constexpr unsigned char signature[] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    constexpr std::uint32_t header = 0x49484452;
    constexpr std::uint32_t image = 0x49444154;
    constexpr std::uint32_t end = 0x49454e44;
    constexpr std::size_t chunkOverhead = 12; // Length・Type・CRC
    if (a_png.size() < sizeof(signature) + chunkOverhead + 13 ||
        std::memcmp(a_png.data(), signature, sizeof(signature)) != 0)
    {
        return false;
    }
    auto chunks = a_png.subspan(sizeof(signature));
    if (read_big_u32(chunks) != 13 || read_big_u32(chunks.subspan(4)) != header)
    {
        return false;
    }
    const auto width = read_big_u32(chunks.subspan(8));
    const auto height = read_big_u32(chunks.subspan(12));
    if (width == 0 || height == 0 || width > k_textureDimensionLimit || height > k_textureDimensionLimit ||
        std::uint64_t{width} * height * 4 > k_maxDecodedPngBytes)
    {
        return false;
    }

    bool hasImage = false;
    chunks = chunks.subspan(chunkOverhead + 13);
    while (chunks.size() >= chunkOverhead)
    {
        const auto size = read_big_u32(chunks);
        const auto type = read_big_u32(chunks.subspan(4));
        if (size > chunks.size() - chunkOverhead || type == header)
        {
            return false;
        }
        if (type == end)
        {
            return hasImage && size == 0 && chunks.size() == chunkOverhead;
        }
        hasImage |= type == image && size != 0;
        chunks = chunks.subspan(chunkOverhead + size);
    }
    return false;
}
} // namespace

Result<const aiScene *> open_glb(Assimp::Importer &a_importer, std::span<const std::byte> a_bytes,
                                GlbSkinSource &a_skin)
{
    using sceneResult = Result<const aiScene *>;
    if (!has_valid_glb_layout(a_bytes))
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "GlbSource.container"});
    }
    const auto jsonLength = read_little_u32(a_bytes.subspan(k_headerBytes));
    const std::string_view json(reinterpret_cast<const char *>(a_bytes.data() + k_headerBytes + k_chunkHeaderBytes),
                                jsonLength);
    // has_valid_glb_layout で境界検証済みの Chunk だけを参照する
    std::span<const std::byte> binary;
    auto remaining = a_bytes.subspan(k_headerBytes + k_chunkHeaderBytes + jsonLength);
    while (!remaining.empty())
    {
        const auto length = read_little_u32(remaining);
        if (read_little_u32(remaining.subspan(4)) == k_binaryChunk)
        {
            binary = remaining.subspan(k_chunkHeaderBytes, length);
            break;
        }
        remaining = remaining.subspan(k_chunkHeaderBytes + length);
    }
    auto skin = read_skin_source(json, binary);
    if (!skin.has_value())
    {
        return sceneResult::failure(*skin.try_error());
    }
    const bool hasSkin = !skin.try_value()->joints.empty();
    auto input = std::make_unique<GlbInput>(a_bytes);
    auto *borrowed = input.get();
    a_importer.SetIOHandler(input.release());
    // Assimp の glTF Importer が反転させる V を戻し、CueEngine の画像と同じ上原点に揃える
    constexpr unsigned int flags = aiProcess_Triangulate | aiProcess_GenNormals | aiProcess_FlipUVs |
                                   aiProcess_ValidateDataStructure;
    // Joint の重みが異なる同位置頂点は Assimp の頂点統合では同一になり得る
    const auto *scene = a_importer.ReadFile(k_inputName.data(), flags | (hasSkin ? 0 : aiProcess_JoinIdenticalVertices));
    if (!borrowed->finish())
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "GlbSource.external_file"});
    }
    if (!scene || !scene->mRootNode || !scene->HasMeshes() || !scene->HasMaterials())
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument,
                                     std::string("GlbSource.read:") + a_importer.GetErrorString()});
    }
    aiString version;
    if (!scene->mMetaData || !scene->mMetaData->Get(AI_METADATA_SOURCE_FORMAT_VERSION, version) ||
        std::string_view(version.C_Str(), version.length) != "2.0")
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "GlbSource.asset_version"});
    }
    if (scene->HasAnimations() != hasSkin || std::ranges::any_of(std::span(scene->mMeshes, scene->mNumMeshes),
        [hasSkin](const aiMesh *a_mesh)
        { return !a_mesh || a_mesh->HasBones() != hasSkin || a_mesh->mNumAnimMeshes != 0; }))
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument,
                                     hasSkin ? "GlbSource.skin_mesh_required" : "GlbSource.static_required"});
    }
    a_skin = skin.take_value();
    return sceneResult::success(scene);
}

namespace
{
/// @brief 指定した役割の UV0 用画像を取得し、外部 URI や PNG 以外の画像を拒否する
Result<std::span<const std::byte>> read_embedded_png(const aiScene &a_scene, const aiMaterial &a_material,
                                                   aiTextureType a_type, unsigned int a_index)
{
    using PngResult = Result<std::span<const std::byte>>;
    if (a_material.GetTextureCount(a_type) <= a_index)
    {
        return PngResult::success({});
    }
    aiString reference;
    unsigned int uvIndex = 0;
    aiUVTransform uvTransform;
    if (a_material.GetTexture(a_type, a_index, &reference, nullptr, &uvIndex) != AI_SUCCESS ||
        uvIndex != 0 || a_material.Get(AI_MATKEY_UVTRANSFORM(a_type, a_index), uvTransform) == AI_SUCCESS)
    {
        const char *operation = a_type == aiTextureType_BASE_COLOR ? "GlbSource.base_color_uv"
            : a_type == aiTextureType_NORMALS ? "GlbSource.normal_uv"
            : a_type == aiTextureType_EMISSIVE ? "GlbSource.emissive_uv"
            : a_type == aiTextureType_LIGHTMAP || a_type == aiTextureType_AMBIENT_OCCLUSION ? "GlbSource.occlusion_uv"
            : "GlbSource.metallic_roughness_uv";
        return PngResult::failure({ErrorCategory::InvalidArgument, operation});
    }

    // 内部 Image Index だけを受理し、名前の一致で外部 Image を代用させない
    const std::string_view uri(reference.C_Str(), reference.length);
    unsigned int textureIndex = 0;
    if (!uri.starts_with('*'))
    {
        return PngResult::failure({ErrorCategory::InvalidArgument, "GlbSource.embedded_image_required"});
    }
    const auto last = uri.data() + uri.size();
    const auto parsed = std::from_chars(uri.data() + 1, last, textureIndex);
    if (parsed.ec != std::errc{} || parsed.ptr != last || textureIndex >= a_scene.mNumTextures || !a_scene.mTextures)
    {
        return PngResult::failure({ErrorCategory::InvalidArgument, "GlbSource.embedded_image_index"});
    }
    const auto *texture = a_scene.mTextures[textureIndex];
    if (!texture || texture->mHeight != 0 || !texture->pcData)
    {
        return PngResult::failure({ErrorCategory::InvalidArgument, "GlbSource.embedded_png_required"});
    }
    const std::span png(reinterpret_cast<const std::byte *>(texture->pcData), texture->mWidth);
    if (!has_valid_png_layout(png))
    {
        return PngResult::failure({ErrorCategory::InvalidArgument, "GlbSource.embedded_png_required"});
    }
    return PngResult::success(png);
}
} // namespace

Result<GlbMaterial> read_glb_material(const aiScene &a_scene, unsigned int a_materialIndex)
{
    using materialResult = Result<GlbMaterial>;
    if (a_materialIndex >= a_scene.mNumMaterials || !a_scene.mMaterials[a_materialIndex])
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.material_index"});
    }
    const auto &material = *a_scene.mMaterials[a_materialIndex];
    const auto label = material_name(material);
    const std::string_view name(label.C_Str(), label.length);
    if (!is_valid_utf8_text(name))
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.material_name"});
    }
    MaterialAlpha alpha;
    aiString alphaMode;
    if (material.Get(AI_MATKEY_GLTF_ALPHAMODE, alphaMode) == AI_SUCCESS)
    {
        const std::string_view mode(alphaMode.C_Str(), alphaMode.length);
        if (mode == "MASK")
        {
            alpha.mode = MaterialAlphaMode::Masked;
        }
        else if (mode == "BLEND")
        {
            alpha.mode = MaterialAlphaMode::Translucent;
        }
        else if (mode != "OPAQUE")
        {
            return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.alpha_mode"});
        }
    }
    material.Get(AI_MATKEY_GLTF_ALPHACUTOFF, alpha.cutoff);
    if (!is_valid_material_alpha(alpha))
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.alpha_cutoff"});
    }

    // 重複しない Material 名は元 File の Material の並びが変わっても同じ Slot を維持する
    const bool hasUniqueName = !name.empty() && std::ranges::none_of(
        std::span(a_scene.mMaterials, a_scene.mNumMaterials), [&](const aiMaterial *a_other)
        { return a_other && a_other != &material && material_name(*a_other) == label; });
    auto key = hasUniqueName ? "glb:name:" + std::string(name) : "glb:index:" + std::to_string(a_materialIndex);
    auto displayName = name.empty() ? "Material " + std::to_string(a_materialIndex + 1) : std::string(name);

    aiColor4D factor(1, 1, 1, 1);
    material.Get(AI_MATKEY_BASE_COLOR, factor);
    // OPAQUE でも入力 Alpha を保存し、後から Masked に変更しても元の係数へ戻せるようにする
    const std::array<float, 4> color = {factor.r, factor.g, factor.b, factor.a};
    if (!std::ranges::all_of(color, [](float a_value) { return std::isfinite(a_value) && a_value >= 0 && a_value <= 1; }))
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.base_color"});
    }
    // 係数を省略した glTF Material にも仕様上の既定値を割り当てる
    MetallicRoughness values{1.0f, 1.0f};
    material.Get(AI_MATKEY_METALLIC_FACTOR, values.metallic);
    material.Get(AI_MATKEY_ROUGHNESS_FACTOR, values.roughness);
    if (!is_valid_metallic_roughness(values))
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.metallic_roughness"});
    }
    const auto baseColor = read_embedded_png(a_scene, material, aiTextureType_BASE_COLOR, 0);
    if (!baseColor.has_value())
    {
        return materialResult::failure(*baseColor.try_error());
    }
    const auto map = read_embedded_png(a_scene, material, AI_MATKEY_GLTF_PBRMETALLICROUGHNESS_METALLICROUGHNESS_TEXTURE);
    if (!map.has_value())
    {
        return materialResult::failure(*map.try_error());
    }
    // UV0 の画像をそのまま借用し、Linear と sRGB の分離は共通の Import 計画で行う
    const auto aoType = material.GetTextureCount(aiTextureType_LIGHTMAP) ? aiTextureType_LIGHTMAP
                                                                       : aiTextureType_AMBIENT_OCCLUSION;
    const auto normal = read_embedded_png(a_scene, material, aiTextureType_NORMALS, 0);
    const auto emissive = read_embedded_png(a_scene, material, aiTextureType_EMISSIVE, 0);
    const auto occlusion = read_embedded_png(a_scene, material, aoType, 0);
    if (!normal.has_value() || !emissive.has_value() || !occlusion.has_value())
    {
        return materialResult::failure(!normal.has_value() ? *normal.try_error()
            : !emissive.has_value() ? *emissive.try_error() : *occlusion.try_error());
    }
    SurfaceLayers layers;
    aiColor3D emission(0, 0, 0);
    float intensity = 1.0f;
    material.Get(AI_MATKEY_COLOR_EMISSIVE, emission);
    material.Get(AI_MATKEY_EMISSIVE_INTENSITY, intensity);
    layers.emissive = {emission.r * intensity, emission.g * intensity, emission.b * intensity};
    material.Get(AI_MATKEY_GLTF_TEXTURE_SCALE(aiTextureType_NORMALS, 0), layers.normalScale);
    if (material.Get(AI_MATKEY_GLTF_TEXTURE_STRENGTH(aoType, 0), layers.occlusionStrength) != AI_SUCCESS)
    {
        // 固定版 Assimp 6.0.4 の glTF 読込では公開マクロと異なるキーに AO 強度が格納される
        material.Get("$tex.file.strength", aoType, 0, layers.occlusionStrength);
    }
    material.Get(AI_MATKEY_CLEARCOAT_FACTOR, layers.clearCoat);
    material.Get(AI_MATKEY_CLEARCOAT_ROUGHNESS_FACTOR, layers.coatRoughness);
    if (!is_valid_surface_layers(layers))
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.surface_layers"});
    }
    return materialResult::success(
        {std::move(key), std::move(displayName), color, *baseColor.try_value(), values, *map.try_value(), alpha,
         {layers, *normal.try_value(), *emissive.try_value(), *occlusion.try_value()}});
}
} // namespace cue::detail
