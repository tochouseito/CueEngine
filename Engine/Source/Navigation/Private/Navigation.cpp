#include <Navigation/Navigation.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

#include <DetourCrowd.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>
#include <DetourNavMeshQuery.h>
#include <DetourTileCache.h>
#include <DetourTileCacheBuilder.h>
#include <Recast.h>

namespace cue
{
namespace
{
using coordinates = std::array<float, 3>;
using buildResult = Result<std::unique_ptr<Navigation>>;

// タイルの幅は Detour の 8 bit セル数、最大タイル数は 32 bit Poly Ref の Tile / Poly 部分に収める
constexpr int k_tileSize = 96;
constexpr int k_tilesLimit = 2048;
constexpr int k_polygonsPerTile = 2048;
constexpr int k_queryNodes = 8192;
constexpr int k_maxLayers = 8;
constexpr int k_cells = k_tileSize * k_tileSize;
constexpr std::size_t k_maxBakeBytes = 4 * 1024 * 1024;

// 同じ Scene を別のプロセスで展開しても一致するよう、ポインターや構造体の Padding を含めない
struct Signature final
{
    std::uint64_t value = 14695981039346656037ull;

    /// @brief 位置・係数などの 32 bit 値を順に混ぜる
    void add(std::uint32_t a_bits) noexcept
    {
        value = (value ^ a_bits) * 1099511628211ull;
    }

    /// @brief 正負のゼロを同じ座標として扱う
    void number(float a_value) noexcept
    {
        add(std::bit_cast<std::uint32_t>(a_value == 0.0f ? 0.0f : a_value));
    }

    /// @brief 三角形と障害物を座標ごとに識別する
    void position(const coordinates &a_value) noexcept
    {
        for (auto value : a_value)
        {
            number(value);
        }
    }
};

/// @brief float3 の隣接 Member を配列として渡さず、Detour の 3 要素へ明示変換する
[[nodiscard]] coordinates xyz(math::float3 a_point) noexcept
{
    return {a_point.x, a_point.y, a_point.z};
}

/// @brief Detour が所有する座標を計算用の値に戻す
[[nodiscard]] math::float3 point(const float *a_values) noexcept
{
    return {a_values[0], a_values[1], a_values[2]};
}

/// @brief タイル内の一時レイヤーを無圧縮で保持し、別の圧縮 SDK を実行側へ追加しない
struct LayerStorage final : dtTileCacheCompressor
{
    /// @brief 圧縮しないため必要量は入力と一致する
    int maxCompressedSize(const int a_size) override
    {
        return a_size;
    }

    /// @brief Detour が用意した出力領域の大きさを検証してからコピーする
    dtStatus compress(const unsigned char *a_src, int a_size, unsigned char *a_dst, int a_limit,
                      int *a_written) override
    {
        if (!a_src || !a_dst || !a_written || a_size < 0 || a_size > a_limit)
        {
            return DT_FAILURE | DT_INVALID_PARAM;
        }
        std::memcpy(a_dst, a_src, static_cast<std::size_t>(a_size));
        *a_written = a_size;
        return DT_SUCCESS;
    }

    /// @brief 保存時と同じサイズ検査を適用する
    dtStatus decompress(const unsigned char *a_src, int a_size, unsigned char *a_dst, int a_limit,
                        int *a_written) override
    {
        return compress(a_src, a_size, a_dst, a_limit, a_written);
    }
};

// Detour へ渡す配列は Tile 生成が終わるまで同じ所有者で維持する
struct Links final
{
    std::vector<float> endpoints;
    std::vector<float> radii;
    std::vector<unsigned short> flags;
    std::vector<unsigned char> areas;
    std::vector<unsigned char> directions;

    /// @brief ジャンプ・梯子・扉を種別ごとの領域として登録し、閉じた扉は接続に含めない
    bool append(const NavigationGeometry &a_input)
    {
        const auto &settings = a_input.settings;
        const auto &origin = a_input.world.values[3];
        const auto target = xyz(settings.destination);
        if (radii.size() >= k_polygonsPerTile || (origin[0] == target[0] && origin[1] == target[1] &&
                                                  origin[2] == target[2]))
        {
            return false;
        }
        endpoints.insert(endpoints.end(), {origin[0], origin[1], origin[2], target[0], target[1], target[2]});
        radii.push_back(settings.radius);
        flags.push_back(1);
        areas.push_back(static_cast<unsigned char>(settings.linkKind) + 1);
        directions.push_back(settings.bidirectional ? DT_OFFMESH_CON_BIDIR : 0);
        return true;
    }
};

/// @brief Recast で歩行可能として残した領域にだけ検索フラグを付ける
struct WalkableAreas final : dtTileCacheMeshProcess
{
    const Links *links = nullptr;

    /// @brief TileCache の内部番号を Detour の通常歩行領域へ変換する
    void process(dtNavMeshCreateParams *a_params, unsigned char *a_areas, unsigned short *a_flags) override
    {
        for (int i = 0; i < a_params->polyCount; ++i)
        {
            a_flags[i] = a_areas[i] == DT_TILECACHE_WALKABLE_AREA ? 1 : 0;
            a_areas[i] = 0;
        }
        if (links && !links->radii.empty())
        {
            a_params->offMeshConCount = static_cast<int>(links->radii.size());
            a_params->offMeshConVerts = links->endpoints.data();
            a_params->offMeshConRad = links->radii.data();
            a_params->offMeshConFlags = links->flags.data();
            a_params->offMeshConAreas = links->areas.data();
            a_params->offMeshConDir = links->directions.data();
        }
    }
};

struct Bounds final
{
    coordinates low{};
    coordinates high{};

    /// @brief 初期値を逆転させ、最初の点も同じ更新手順で取り込む
    Bounds()
    {
        low.fill((std::numeric_limits<float>::max)());
        high.fill((std::numeric_limits<float>::lowest)());
    }

    /// @brief 各軸の範囲を拡張する
    void extend(const coordinates &a_point)
    {
        for (std::size_t i = 0; i < 3; ++i)
        {
            low[i] = (std::min)(low[i], a_point[i]);
            high[i] = (std::max)(high[i], a_point[i]);
        }
    }
};

struct BuildGeometry final
{
    Bounds floor;
    std::vector<float> vertices;
    std::vector<int> indices;
    std::vector<Bounds> obstacles;
    Links links;

    /// @brief Model と高さ格子で同じ三角形入力を使う。鏡映時も歩行可能な表の向きを保つ
    bool collect_triangles(const NavigationGeometry &a_input, std::stop_token a_stop)
    {
        const auto &mesh = *a_input.triangles;
        const bool isFloor = a_input.settings.role == NavigationRole::Surface;
        constexpr auto limit = static_cast<std::size_t>((std::numeric_limits<int>::max)());
        if (mesh.positions.size() < 3 || mesh.positions.size() > (limit - vertices.size()) / 3 ||
            mesh.indices.empty() || mesh.indices.size() % 3 != 0 || mesh.indices.size() > limit - indices.size())
        {
            return false;
        }
        const auto base = static_cast<int>(vertices.size() / 3);
        Bounds box;
        for (const auto &vertex : mesh.positions)
        {
            if (a_stop.stop_requested())
            {
                return false;
            }
            const auto world = math::transform_point(vertex, a_input.world);
            if (!world.has_value() || !math::is_finite(*world.try_value()))
            {
                return false;
            }
            const auto pos = xyz(*world.try_value());
            if (isFloor)
            {
                floor.extend(pos);
                vertices.insert(vertices.end(), pos.begin(), pos.end());
            }
            else
            {
                box.extend(pos);
            }
        }
        const auto &m = a_input.world.values;
        const auto row = [&](int a_i) { return math::float3{m[a_i][0], m[a_i][1], m[a_i][2]}; };
        const bool mirrored = math::dot(math::cross(row(0), row(1)), row(2)) < 0;
        for (std::size_t i = 0; i < mesh.indices.size(); i += 3)
        {
            const auto a = mesh.indices[i];
            const auto b = mesh.indices[i + 1];
            const auto c = mesh.indices[i + 2];
            if (a >= mesh.positions.size() || b >= mesh.positions.size() || c >= mesh.positions.size())
            {
                return false;
            }
            if (isFloor)
            {
                indices.insert(indices.end(), {base + static_cast<int>(a), base + static_cast<int>(mirrored ? c : b),
                                               base + static_cast<int>(mirrored ? b : c)});
            }
        }
        if (!isFloor)
        {
            obstacles.push_back(box);
        }
        return true;
    }

    /// @brief 床の上面は Transform の回転と傾きを保持し、障害物は全頂点を囲む保守的な領域にする
    [[nodiscard]] bool collect(const NavigationGeometry &a_input, std::stop_token a_stop)
    {
        if (!a_input.settings.valid() || !math::is_finite(a_input.world))
        {
            return false;
        }
        if (!a_input.settings.isEnabled)
        {
            return true;
        }
        if (a_input.settings.role == NavigationRole::Link)
        {
            return links.append(a_input);
        }
        if (a_input.triangles)
        {
            return collect_triangles(a_input, a_stop);
        }
        if (a_input.settings.source == NavigationSource::StaticMesh ||
            a_input.settings.source == NavigationSource::Terrain)
        {
            return false;
        }
        const bool isFloor = a_input.settings.role == NavigationRole::Surface;
        Bounds box;
        const auto e = a_input.settings.halfExtents;
        const int base = static_cast<int>(vertices.size() / 3);
        for (int mask = 0; mask < (isFloor ? 4 : 8); ++mask)
        {
            const auto corner = math::transform_point(
                math::float3{mask & 1 ? e.x : -e.x, mask & 4 ? -e.y : e.y, mask & 2 ? e.z : -e.z}, a_input.world);
            if (!corner.has_value())
            {
                return false;
            }
            const auto pos = xyz(*corner.try_value());
            if (isFloor)
            {
                floor.extend(pos);
                vertices.insert(vertices.end(), pos.begin(), pos.end());
            }
            else
            {
                box.extend(pos);
            }
        }
        if (isFloor)
        {
            // +Y 面が歩行面になる巻き順。負のスケールで裏返った面は歩行対象外
            indices.insert(indices.end(), {base, base + 2, base + 1, base + 1, base + 2, base + 3});
        }
        else
        {
            obstacles.push_back(box);
        }
        return true;
    }
};

// 外部データには Detour の構造体や PolyRef を保存せず、固定サイズの高さ・領域・隣接セルだけを含める
struct BakedLayer final
{
    unsigned short minimum = 0;
    unsigned short maximum = 0;
    std::array<unsigned char, k_cells> heights{};
    std::array<unsigned char, k_cells> areas{};
    std::array<unsigned char, k_cells> connections{};
};

using layerList = std::vector<BakedLayer>;
using compiledLayers = std::vector<std::vector<unsigned char>>;

struct PreparedTile final
{
    std::uint64_t signature = 0;
    std::shared_ptr<const layerList> layers;
    // 実行中だけ使う検証済み Detour タイル。別の Mesh に登録する際は隣接リンクのために複製する
    std::shared_ptr<const compiledLayers> compiled;
};

/// @brief 同一タイルの複数の高さを別レイヤーとして登録し、Detour への所有権移譲後に Mesh を生成する
[[nodiscard]] bool publish_layer(dtTileCache &a_cache, dtNavMesh &a_navMesh, LayerStorage &a_storage,
                                 const BakedLayer &a_layer, const dtTileCacheParams &a_config,
                                 int a_x, int a_z, int a_index)
{
    dtTileCacheLayerHeader header{};
    header.magic = DT_TILECACHE_MAGIC;
    header.version = DT_TILECACHE_VERSION;
    header.tx = a_x;
    header.ty = a_z;
    header.tlayer = a_index;
    header.bmin[0] = a_config.orig[0] + a_x * k_tileSize * a_config.cs;
    header.bmin[1] = a_config.orig[1] + a_layer.minimum * a_config.ch;
    header.bmin[2] = a_config.orig[2] + a_z * k_tileSize * a_config.cs;
    header.bmax[0] = header.bmin[0] + k_tileSize * a_config.cs;
    header.bmax[1] = a_config.orig[1] + a_layer.maximum * a_config.ch;
    header.bmax[2] = header.bmin[2] + k_tileSize * a_config.cs;
    header.width = header.height = k_tileSize;
    header.maxx = header.maxy = k_tileSize - 1;
    header.hmin = a_layer.minimum;
    header.hmax = a_layer.maximum;
    unsigned char *data = nullptr;
    int size = 0;
    if (dtStatusFailed(dtBuildTileCacheLayer(&a_storage, &header, a_layer.heights.data(), a_layer.areas.data(),
                                             a_layer.connections.data(), &data, &size)))
    {
        return false;
    }
    dtCompressedTileRef tile{};
    if (dtStatusFailed(a_cache.addTile(data, size, DT_COMPRESSEDTILE_FREE_DATA, &tile)))
    {
        dtFree(data);
        return false;
    }
    return dtStatusSucceed(a_cache.buildNavMeshTile(tile, &a_navMesh));
}

/// @brief 隣接タイルとの境界で歩行領域を削らないよう、半径と輪郭計算分だけ広げた範囲を処理する
[[nodiscard]] bool rasterize_tile(const BuildGeometry &a_geometry, const dtTileCacheParams &a_config,
                                  layerList &a_output, std::stop_token a_stop,
                                  float a_slope, int a_x, int a_z)
{
    const int radius = static_cast<int>(std::ceil(a_config.walkableRadius / a_config.cs));
    const int height = static_cast<int>(std::ceil(a_config.walkableHeight / a_config.ch));
    const int climb = static_cast<int>(std::floor(a_config.walkableClimb / a_config.ch));
    const int border = radius + 3;
    const int side = k_tileSize + 2 * border;
    const coordinates low{a_config.orig[0] + (a_x * k_tileSize - border) * a_config.cs, a_config.orig[1],
                          a_config.orig[2] + (a_z * k_tileSize - border) * a_config.cs};
    const coordinates high{low[0] + side * a_config.cs, a_geometry.floor.high[1] + a_config.walkableHeight + a_config.ch,
                           low[2] + side * a_config.cs};
    rcContext context(false);
    rcHeightfield field;
    if (!rcCreateHeightfield(&context, field, side, side, low.data(), high.data(), a_config.cs, a_config.ch))
    {
        return false;
    }
    const auto vertexCount = static_cast<int>(a_geometry.vertices.size() / 3);
    // タイル外の三角形を Recast に渡さず、斜面計算も必要な範囲に限定する
    std::vector<int> indices;
    for (std::size_t i = 0; i < a_geometry.indices.size(); i += 3)
    {
        if (a_stop.stop_requested())
        {
            return false;
        }
        const auto *triangle = a_geometry.indices.data() + i;
        const auto *a = a_geometry.vertices.data() + 3 * triangle[0];
        const auto *b = a_geometry.vertices.data() + 3 * triangle[1];
        const auto *c = a_geometry.vertices.data() + 3 * triangle[2];
        if ((std::max)({a[0], b[0], c[0]}) >= low[0] && (std::min)({a[0], b[0], c[0]}) <= high[0] &&
            (std::max)({a[2], b[2], c[2]}) >= low[2] && (std::min)({a[2], b[2], c[2]}) <= high[2])
        {
            indices.insert(indices.end(), triangle, triangle + 3);
        }
    }
    if (indices.empty())
    {
        return true;
    }
    const auto triangleCount = static_cast<int>(indices.size() / 3);
    std::vector<unsigned char> areas(triangleCount);
    if (a_slope == 0.0f)
    {
        // Recast は法線の Y を cos(angle) より大きい場合に限り採用する。0 度なら水平な上面だけを明示する
        for (int i = 0; i < triangleCount; ++i)
        {
            const auto vertex = [&](int a_index)
            {
                return point(a_geometry.vertices.data() + 3 * indices[3 * i + a_index]);
            };
            const auto v0 = vertex(0);
            const auto v1 = vertex(1);
            const auto v2 = vertex(2);
            if (v0.y == v1.y && v0.y == v2.y && math::cross(v1 - v0, v2 - v0).y > 0)
            {
                areas[i] = RC_WALKABLE_AREA;
            }
        }
    }
    else
    {
        rcMarkWalkableTriangles(&context, a_slope, a_geometry.vertices.data(), vertexCount, indices.data(),
                                triangleCount, areas.data());
    }
    if (!rcRasterizeTriangles(&context, a_geometry.vertices.data(), vertexCount, indices.data(), areas.data(),
                              triangleCount, field, climb))
    {
        return false;
    }
    rcFilterLowHangingWalkableObstacles(&context, climb, field);
    rcFilterLedgeSpans(&context, height, climb, field);
    rcFilterWalkableLowHeightSpans(&context, height, field);
    rcCompactHeightfield compact;
    if (!rcBuildCompactHeightfield(&context, height, climb, field, compact))
    {
        return false;
    }
    if (compact.spanCount == 0)
    {
        return true;
    }
    // 頭上の障害物も Agent の身長で判定してから半径分だけ通路を縮小する
    for (const auto &box : a_geometry.obstacles)
    {
        auto minimum = box.low;
        minimum[1] -= a_config.walkableHeight;
        rcMarkBoxArea(&context, minimum.data(), box.high.data(), RC_NULL_AREA, compact);
    }
    rcHeightfieldLayerSet layers;
    if (!rcErodeWalkableArea(&context, radius, compact) ||
        !rcBuildHeightfieldLayers(&context, compact, border, height, layers) || layers.nlayers > k_maxLayers)
    {
        return false;
    }
    a_output.resize(layers.nlayers);
    for (int i = 0; i < layers.nlayers; ++i)
    {
        const auto &source = layers.layers[i];
        if (source.width != k_tileSize || source.height != k_tileSize)
        {
            return false;
        }
        auto &target = a_output[i];
        target.minimum = static_cast<unsigned short>(source.hmin);
        target.maximum = static_cast<unsigned short>(source.hmax);
        std::copy_n(source.heights, k_cells, target.heights.begin());
        std::copy_n(source.areas, k_cells, target.areas.begin());
        std::copy_n(source.cons, k_cells, target.connections.begin());
    }
    return true;
}
} // namespace

struct NavigationStateData final
{
    NavigationSettings profile;
    dtTileCacheParams config{};
    int columns = 0;
    int rows = 0;
    std::uint64_t gridKey = 0;
    Links links;
    std::vector<PreparedTile> tiles;
    std::size_t rebuilt = 0;
};

struct Navigation::State final
{
    NavigationSnapshot snapshot;
    NavigationSettings profile;
    LayerStorage storage;
    WalkableAreas areas;
    dtTileCacheAlloc allocator;
    dtTileCache cache;
    dtNavMesh mesh;
    dtNavMeshQuery query;
    dtQueryFilter filter;
    dtCrowd crowd;
    std::vector<int> slots;
    std::vector<math::float3> lastPositions;
    std::vector<math::float3> lastTargets;

    /// @brief 遮断位置の反対側の Polygon を選び直さず、経路の終端まで到達することを事前に検証する
    [[nodiscard]] bool search(math::float3 a_from, math::float3 a_to, dtPolyRef &a_endRef,
                              coordinates &a_target, std::vector<math::float3> *a_path) const
    {
        if (!math::is_finite(a_from) || !math::is_finite(a_to))
        {
            return false;
        }
        const coordinates extents{profile.radius, profile.height, profile.radius};
        const auto from = xyz(a_from);
        const auto to = xyz(a_to);
        coordinates start{};
        dtPolyRef startRef = 0;
        if (dtStatusFailed(query.findNearestPoly(from.data(), extents.data(), &filter, &startRef, start.data())) ||
            !startRef || dtStatusFailed(query.findNearestPoly(to.data(), extents.data(), &filter, &a_endRef,
                                                               a_target.data())) || !a_endRef)
        {
            return false;
        }
        std::vector<dtPolyRef> polys(k_queryNodes);
        int count = 0;
        const auto result = query.findPath(startRef, a_endRef, start.data(), a_target.data(), &filter, polys.data(),
                                           &count, k_queryNodes);
        if (!dtStatusSucceed(result) || count == 0 || polys[count - 1] != a_endRef ||
            (result & (DT_PARTIAL_RESULT | DT_BUFFER_TOO_SMALL | DT_OUT_OF_NODES)))
        {
            return false;
        }
        if (a_path)
        {
            std::vector<float> corners(3 * (count + 2));
            int points = 0;
            if (dtStatusFailed(query.findStraightPath(start.data(), a_target.data(), polys.data(), count,
                                                       corners.data(), nullptr, nullptr, &points, count + 2)))
            {
                return false;
            }
            for (int i = 0; i < points; ++i)
            {
                a_path->push_back(point(corners.data() + i * 3));
            }
        }
        return true;
    }
};

Navigation::Navigation(CreateToken, std::unique_ptr<State> a_state) : m_state(std::move(a_state))
{
}

Navigation::~Navigation() = default;

namespace
{
using prepareResult = Result<std::shared_ptr<NavigationStateData>>;

/// @brief 変換済みの形状から影響を受けるタイルだけに印を付ける。Scene と ECS の列挙順には依存しない
[[nodiscard]] bool identify_tiles(NavigationStateData &a_data, const BuildGeometry &a_geometry, std::stop_token a_stop)
{
    const auto &config = a_data.config;
    const auto width = config.cs * k_tileSize;
    const auto margin = (std::ceil(config.walkableRadius / config.cs) + 3) * config.cs;
    Signature grid;
    grid.add(a_data.columns);
    grid.add(a_data.rows);
    grid.position({config.orig[0], config.orig[1], config.orig[2]});
    grid.number(a_geometry.floor.high[1]);
    grid.number(config.walkableHeight);
    grid.number(config.walkableRadius);
    grid.number(config.walkableClimb);
    grid.number(a_data.profile.maxSlope);
    a_data.gridKey = grid.value;

    const auto mark = [&](const Bounds &a_box, std::uint64_t a_key)
    {
        const auto tile = [&](float a_v, int a_axis, int a_count)
        {
            const auto t = std::floor((a_v - config.orig[a_axis]) / width);
            return static_cast<int>(std::clamp(t, 0.0f, static_cast<float>(a_count - 1)));
        };
        const int x0 = tile(a_box.low[0] - margin, 0, a_data.columns);
        const int x1 = tile(a_box.high[0] + margin, 0, a_data.columns);
        const int z0 = tile(a_box.low[2] - margin, 2, a_data.rows);
        const int z1 = tile(a_box.high[2] + margin, 2, a_data.rows);
        // 同じ形状が複数ある場合も数の差を検知できるよう、十分に混ぜてから加算する
        a_key ^= a_key >> 31;
        a_key *= 0x9e3779b97f4a7c15ull;
        a_key ^= a_key >> 27;
        for (int z = z0; z <= z1; ++z)
        {
            for (int x = x0; x <= x1; ++x)
            {
                a_data.tiles[z * a_data.columns + x].signature += a_key;
            }
        }
    };
    for (std::size_t i = 0; i < a_geometry.indices.size(); i += 3)
    {
        if (a_stop.stop_requested())
        {
            return false;
        }
        Signature key;
        key.add(1);
        Bounds bounds;
        for (int j = 0; j < 3; ++j)
        {
            const auto pos = xyz(point(a_geometry.vertices.data() + 3 * a_geometry.indices[i + j]));
            key.position(pos);
            bounds.extend(pos);
        }
        mark(bounds, key.value);
    }
    for (const auto &box : a_geometry.obstacles)
    {
        Signature key;
        key.add(2);
        key.position(box.low);
        key.position(box.high);
        mark(box, key.value);
    }
    for (std::size_t i = 0; i < a_data.links.radii.size(); ++i)
    {
        Signature key;
        key.add(3);
        const auto from = xyz(point(a_data.links.endpoints.data() + 6 * i));
        const auto to = xyz(point(a_data.links.endpoints.data() + 6 * i + 3));
        key.position(from);
        key.position(to);
        key.number(a_data.links.radii[i]);
        key.add(a_data.links.areas[i]);
        key.add(a_data.links.directions[i]);
        Bounds box;
        box.extend(from);
        box.extend(to);
        mark(box, key.value);
    }
    return true;
}

/// @brief Scene が引用符や改行の特別な処理を必要としない 16 進数列を作る
void append_field(std::string &a_text, std::uint64_t a_value)
{
    char field[16];
    auto result = std::to_chars(field, field + sizeof(field), a_value, 16);
    a_text.append(field, result.ptr);
    a_text.push_back(',');
}

/// @brief 破損検知のためレイヤー列全体のチェック値を得る
[[nodiscard]] std::uint64_t checksum(std::string_view a_text) noexcept
{
    Signature sig;
    for (unsigned char c : a_text)
    {
        sig.add(c);
    }
    return sig.value;
}

/// @brief 数値が途中で切れたり、上限を越えていたら復元しない
[[nodiscard]] bool read_field(std::string_view &a_text, std::uint64_t &a_value) noexcept
{
    if (a_text.empty())
    {
        return false;
    }
    const auto end = a_text.data() + a_text.size();
    const auto result = std::from_chars(a_text.data(), end, a_value, 16);
    if (result.ec != std::errc{} || result.ptr == end || *result.ptr != ',')
    {
        return false;
    }
    a_text.remove_prefix(static_cast<std::size_t>(result.ptr - a_text.data()) + 1);
    return true;
}

/// @brief 高さ・通行区分・隣接フラグをまとめたランレングス符号から固定長のタイルだけを復元する
[[nodiscard]] bool read_layer(std::string_view &a_text, BakedLayer &a_layer)
{
    std::uint64_t lo{}, hi{};
    if (!read_field(a_text, lo) || !read_field(a_text, hi) || lo > hi || hi > RC_SPAN_MAX_HEIGHT)
    {
        return false;
    }
    a_layer.minimum = static_cast<unsigned short>(lo);
    a_layer.maximum = static_cast<unsigned short>(hi);
    for (std::size_t i = 0; i < k_cells;)
    {
        std::uint64_t field{};
        if (!read_field(a_text, field))
        {
            return false;
        }
        const auto run = field >> 24;
        const auto height = static_cast<unsigned char>(field);
        const auto area = static_cast<unsigned char>(field >> 8);
        const auto links = static_cast<unsigned char>(field >> 16);
        if (run == 0 || run > k_cells - i || (area != RC_NULL_AREA && area != RC_WALKABLE_AREA))
        {
            return false;
        }
        for (std::size_t j = 0; j < run; ++j, ++i)
        {
            // タイル外への遷移には上位ビットの Portal を使う。直接参照される下位ビットは範囲内に制限する
            if ((i % k_tileSize == 0 && (links & 1)) || (i >= k_cells - k_tileSize && (links & 2)) ||
                (i % k_tileSize == k_tileSize - 1 && (links & 4)) || (i < k_tileSize && (links & 8)))
            {
                return false;
            }
            a_layer.heights[i] = height;
            a_layer.areas[i] = area;
            a_layer.connections[i] = links;
        }
    }
    return true;
}

/// @brief 版・破損・入力の一致を検査してから高さレイヤーを登録する
[[nodiscard]] bool load_bake(NavigationStateData &a_data, std::string_view a_text, std::stop_token a_stop)
{
    constexpr std::string_view k_prefix = "nav1,";
    if (a_text.size() > k_maxBakeBytes || !a_text.starts_with(k_prefix))
    {
        return false;
    }
    a_text.remove_prefix(k_prefix.size());
    std::uint64_t key{};
    if (!read_field(a_text, key) || key != checksum(a_text) || !read_field(a_text, key) || key != a_data.gridKey)
    {
        return false;
    }
    auto remaining = static_cast<std::uint64_t>(a_data.config.maxTiles);
    for (auto &tile : a_data.tiles)
    {
        std::uint64_t count{};
        if (a_stop.stop_requested() || !read_field(a_text, key) || key != tile.signature ||
            !read_field(a_text, count) || count > k_maxLayers || count > remaining)
        {
            return false;
        }
        remaining -= count;
        auto layers = std::make_shared<layerList>(static_cast<std::size_t>(count));
        for (auto &layer : *layers)
        {
            if (!read_layer(a_text, layer))
            {
                return false;
            }
        }
        tile.layers = std::move(layers);
    }
    return a_text.empty();
}

/// @brief 入力を検証し、既存タイルを共有するか必要な部分だけを生成する
[[nodiscard]] prepareResult prepare(std::span<const NavigationGeometry> a_geometry, const NavigationSettings &a_profile,
                                    const NavigationSnapshot &a_previous, std::string_view a_bake, std::stop_token a_stop)
{
    try
    {
        if (!a_profile.valid())
        {
            return prepareResult::failure({ErrorCategory::InvalidArgument, "Navigation.profile"});
        }
        BuildGeometry geometry;
        for (const auto &input : a_geometry)
        {
            if (input.settings.role == NavigationRole::Agent || a_stop.stop_requested() || !geometry.collect(input, a_stop))
            {
                return prepareResult::failure({ErrorCategory::InvalidArgument, "Navigation.geometry"});
            }
        }
        if (geometry.vertices.empty())
        {
            return prepareResult::failure({ErrorCategory::InvalidState, "Navigation.no_surface"});
        }
        // 水平セルは半径あたり最低 2 セルを確保する。垂直方向も最小の Agent が 3 セルを占める
        auto data = std::make_shared<NavigationStateData>();
        auto &config = data->config;
        config.cs = (std::min)(0.15f, a_profile.radius * 0.5f);
        config.ch = 0.05f;
        config.width = config.height = k_tileSize;
        config.walkableHeight = a_profile.height;
        config.walkableRadius = a_profile.radius;
        config.walkableClimb = a_profile.maxStep;
        config.maxSimplificationError = 0.75f;
        config.maxObstacles = 1;
        std::copy_n(geometry.floor.low.data(), 3, config.orig);
        config.orig[1] -= 2 * config.ch;
        const float width = config.cs * k_tileSize;
        const auto nx = std::ceil((geometry.floor.high[0] - geometry.floor.low[0]) / width);
        const auto nz = std::ceil((geometry.floor.high[2] - geometry.floor.low[2]) / width);
        if (!(nx > 0 && nz > 0 && nx * nz <= k_tilesLimit) ||
            (geometry.floor.high[1] - config.orig[1] + config.walkableHeight) / config.ch >= RC_SPAN_MAX_HEIGHT)
        {
            return prepareResult::failure({ErrorCategory::InvalidArgument, "Navigation.mesh_bounds"});
        }
        config.maxTiles = (std::min)(k_tilesLimit, static_cast<int>(nx * nz) * k_maxLayers);
        data->columns = static_cast<int>(nx);
        data->rows = static_cast<int>(nz);
        data->profile = a_profile;
        data->links = std::move(geometry.links);
        data->tiles.resize(data->rows * data->columns);
        if (!identify_tiles(*data, geometry, a_stop))
        {
            return prepareResult::failure({ErrorCategory::InvalidState, "Navigation.cancelled"});
        }
        if (!a_bake.empty())
        {
            if (!load_bake(*data, a_bake, a_stop))
            {
                return prepareResult::failure({ErrorCategory::InvalidArgument, "Navigation.bake_stale"});
            }
            return prepareResult::success(std::move(data));
        }

        const bool sameGrid = a_previous && a_previous->gridKey == data->gridKey &&
                              a_previous->tiles.size() == data->tiles.size();
        std::size_t layerCount = 0;
        for (int z = 0; z < data->rows; ++z)
        {
            for (int x = 0; x < data->columns; ++x)
            {
                if (a_stop.stop_requested())
                {
                    return prepareResult::failure({ErrorCategory::InvalidState, "Navigation.cancelled"});
                }
                const auto i = z * data->columns + x;
                auto &tile = data->tiles[i];
                if (sameGrid && tile.signature == a_previous->tiles[i].signature)
                {
                    tile = a_previous->tiles[i];
                }
                else
                {
                    auto layers = std::make_shared<layerList>();
                    if (!rasterize_tile(geometry, config, *layers, a_stop, a_profile.maxSlope, x, z))
                    {
                        return prepareResult::failure({ErrorCategory::PlatformFailure, "Navigation.tile"});
                    }
                    tile.layers = std::move(layers);
                    ++data->rebuilt;
                }
                layerCount += tile.layers->size();
                if (layerCount > static_cast<std::size_t>(config.maxTiles))
                {
                    return prepareResult::failure({ErrorCategory::InvalidArgument, "Navigation.layer_count"});
                }
            }
        }
        return prepareResult::success(std::move(data));
    }
    catch (...)
    {
        return prepareResult::failure({ErrorCategory::PlatformFailure, "Navigation.prepare"});
    }
}

/// @brief Detour が隣接リンクを更新するため、Worker と旧 Mesh は書き込み可能なデータを共有しない
[[nodiscard]] bool copy_tile(dtNavMesh &a_mesh, const compiledLayers &a_layers)
{
    for (const auto &layer : a_layers)
    {
        auto *data = static_cast<unsigned char *>(dtAlloc(layer.size(), DT_ALLOC_PERM));
        if (!data)
        {
            return false;
        }
        std::memcpy(data, layer.data(), layer.size());
        if (dtStatusFailed(a_mesh.addTile(data, static_cast<int>(layer.size()), DT_TILE_FREE_DATA, 0, nullptr)))
        {
            dtFree(data);
            return false;
        }
    }
    return true;
}
} // namespace

Result<std::shared_ptr<const NavigationTriangles>> make_navigation_terrain(
    std::uint32_t a_columns, std::uint32_t a_rows, float a_spacing, std::span<const float> a_heights)
{
    using terrainResult = Result<std::shared_ptr<const NavigationTriangles>>;
    const auto count = static_cast<std::uint64_t>(a_columns) * a_rows;
    if (a_columns < 2 || a_rows < 2 || count != a_heights.size() ||
        count > (std::numeric_limits<int>::max)() / 6 || !(a_spacing > 0.0f) ||
        !std::isfinite(a_spacing * (std::max)(a_columns, a_rows)))
    {
        return terrainResult::failure({ErrorCategory::InvalidArgument, "Navigation.terrain"});
    }
    try
    {
        auto result = std::make_shared<NavigationTriangles>();
        result->positions.reserve(a_heights.size());
        result->indices.reserve((a_columns - 1) * (a_rows - 1) * 6);
        for (std::uint32_t z = 0; z < a_rows; ++z)
        {
            for (std::uint32_t x = 0; x < a_columns; ++x)
            {
                const auto i = z * a_columns + x;
                if (!std::isfinite(a_heights[i]))
                {
                    return terrainResult::failure({ErrorCategory::InvalidArgument, "Navigation.height"});
                }
                result->positions.push_back({x * a_spacing, a_heights[i], z * a_spacing});
                if (x + 1 < a_columns && z + 1 < a_rows)
                {
                    const auto j = i + a_columns;
                    result->indices.insert(result->indices.end(), {i, j, i + 1, i + 1, j, j + 1});
                }
            }
        }
        return terrainResult::success(std::move(result));
    }
    catch (...)
    {
        return terrainResult::failure({ErrorCategory::PlatformFailure, "Navigation.terrain"});
    }
}

buildResult Navigation::build(std::span<const NavigationGeometry> a_geometry, const NavigationSettings &a_profile,
                              std::stop_token a_stop)
{
    auto data = prepare(a_geometry, a_profile, {}, {}, a_stop);
    return data.has_value() ? publish(data.take_value(), a_stop) : buildResult::failure(*data.try_error());
}

buildResult Navigation::rebuild(NavigationSnapshot a_previous, std::span<const NavigationGeometry> a_geometry,
                                std::stop_token a_stop)
{
    if (!a_previous)
    {
        return buildResult::failure({ErrorCategory::InvalidArgument, "Navigation.snapshot"});
    }
    auto data = prepare(a_geometry, a_previous->profile, a_previous, {}, a_stop);
    return data.has_value() ? publish(data.take_value(), a_stop) : buildResult::failure(*data.try_error());
}

buildResult Navigation::from_bake(std::string_view a_text, std::span<const NavigationGeometry> a_geometry,
                                  const NavigationSettings &a_profile, std::stop_token a_stop)
{
    if (a_text.empty())
    {
        return buildResult::failure({ErrorCategory::InvalidArgument, "Navigation.bake_stale"});
    }
    auto data = prepare(a_geometry, a_profile, {}, a_text, a_stop);
    return data.has_value() ? publish(data.take_value(), a_stop) : buildResult::failure(*data.try_error());
}

Result<std::string> Navigation::bake(std::span<const NavigationGeometry> a_geometry,
                                     const NavigationSettings &a_profile)
{
    auto mesh = build(a_geometry, a_profile);
    if (!mesh.has_value())
    {
        return Result<std::string>::failure(*mesh.try_error());
    }
    try
    {
        const auto data = (*mesh.try_value())->snapshot();
        std::string body;
        append_field(body, data->gridKey);
        for (const auto &tile : data->tiles)
        {
            append_field(body, tile.signature);
            append_field(body, tile.layers->size());
            for (const auto &layer : *tile.layers)
            {
                append_field(body, layer.minimum);
                append_field(body, layer.maximum);
                const auto cell = [&](int a_i) -> std::uint64_t
                {
                    return layer.heights[a_i] | (layer.areas[a_i] << 8) | (layer.connections[a_i] << 16);
                };
                for (int start = 0; start < k_cells;)
                {
                    const auto value = cell(start);
                    int end = start + 1;
                    while (end < k_cells && cell(end) == value)
                    {
                        ++end;
                    }
                    append_field(body, value | (static_cast<std::uint64_t>(end - start) << 24));
                    start = end;
                }
                if (body.size() > k_maxBakeBytes)
                {
                    return Result<std::string>::failure({ErrorCategory::InvalidArgument, "Navigation.bake_limit"});
                }
            }
        }
        std::string text = "nav1,";
        append_field(text, checksum(body));
        if (text.size() + body.size() > k_maxBakeBytes)
        {
            return Result<std::string>::failure({ErrorCategory::InvalidArgument, "Navigation.bake_limit"});
        }
        text += body;
        return Result<std::string>::success(std::move(text));
    }
    catch (...)
    {
        return Result<std::string>::failure({ErrorCategory::PlatformFailure, "Navigation.bake"});
    }
}

NavigationSnapshot Navigation::snapshot() const noexcept
{
    return m_state->snapshot;
}

std::size_t Navigation::rebuilt_tiles() const noexcept
{
    return m_state->snapshot->rebuilt;
}

void Navigation::reset_actors() noexcept
{
    m_state->slots.clear();
    m_state->lastPositions.clear();
    m_state->lastTargets.clear();
}

buildResult Navigation::publish(std::shared_ptr<NavigationStateData> a_data, std::stop_token a_stop)
{
    try
    {
        const auto &config = a_data->config;
        const auto width = config.cs * k_tileSize;
        dtNavMeshParams params{};
        std::copy_n(config.orig, 3, params.orig);
        params.tileWidth = params.tileHeight = width;
        params.maxTiles = config.maxTiles;
        params.maxPolys = k_polygonsPerTile;
        auto state = std::make_unique<State>();
        state->profile = a_data->profile;
        state->snapshot = a_data;
        state->areas.links = &a_data->links;
        if (dtStatusFailed(state->mesh.init(&params)) ||
            dtStatusFailed(state->cache.init(&config, &state->allocator, &state->storage, &state->areas)))
        {
            return buildResult::failure({ErrorCategory::PlatformFailure, "Navigation.init"});
        }
        for (int z = 0; z < a_data->rows; ++z)
        {
            for (int x = 0; x < a_data->columns; ++x)
            {
                if (a_stop.stop_requested())
                {
                    return buildResult::failure({ErrorCategory::InvalidState, "Navigation.cancelled"});
                }
                auto &tile = a_data->tiles[z * a_data->columns + x];
                if (tile.compiled)
                {
                    if (!copy_tile(state->mesh, *tile.compiled))
                    {
                        return buildResult::failure({ErrorCategory::PlatformFailure, "Navigation.copy_tile"});
                    }
                    continue;
                }
                auto compiled = std::make_shared<compiledLayers>();
                for (int i = 0; i < static_cast<int>(tile.layers->size()); ++i)
                {
                    if (!publish_layer(state->cache, state->mesh, state->storage, (*tile.layers)[i], config, x, z, i))
                    {
                        return buildResult::failure({ErrorCategory::PlatformFailure, "Navigation.publish_tile"});
                    }
                    // 通行不可のレイヤーは TileCache で省かれる。生成したタイルだけを次回再利用する
                    if (const auto *layer = state->mesh.getTileAt(x, z, i))
                    {
                        compiled->emplace_back(layer->data, layer->data + layer->dataSize);
                    }
                }
                tile.compiled = std::move(compiled);
            }
        }
        if (dtStatusFailed(state->query.init(&state->mesh, k_queryNodes)))
        {
            return buildResult::failure({ErrorCategory::PlatformFailure, "Navigation.query"});
        }
        return buildResult::success(std::make_unique<Navigation>(CreateToken{}, std::move(state)));
    }
    catch (...)
    {
        return buildResult::failure({ErrorCategory::PlatformFailure, "Navigation.build"});
    }
}

std::vector<math::float3> Navigation::edges() const
{
    const dtNavMesh &mesh = m_state->mesh;
    std::vector<math::float3> lines;
    for (int index = 0; index < mesh.getMaxTiles(); ++index)
    {
        const auto *tile = mesh.getTile(index);
        if (!tile || !tile->header)
        {
            continue;
        }
        for (int p = 0; p < tile->header->polyCount; ++p)
        {
            const auto &polygon = tile->polys[p];
            for (unsigned i = 0; i < polygon.vertCount; ++i)
            {
                lines.push_back(point(tile->verts + 3 * polygon.verts[i]));
                lines.push_back(point(tile->verts + 3 * polygon.verts[(i + 1) % polygon.vertCount]));
            }
        }
    }
    return lines;
}

std::vector<math::float3> Navigation::route(math::float3 a_start, math::float3 a_goal) const
{
    std::vector<math::float3> path;
    dtPolyRef endRef = 0;
    coordinates goal{};
    (void)m_state->search(a_start, a_goal, endRef, goal, &path);
    return path;
}

Result<void> Navigation::update(std::span<NavigationActor> a_actors, float a_seconds)
{
    auto &s = *m_state;
    if (!std::isfinite(a_seconds) || a_seconds < 0 || a_actors.empty() ||
        a_actors.size() > static_cast<std::size_t>((std::numeric_limits<unsigned short>::max)()) ||
        (!s.slots.empty() && s.slots.size() != a_actors.size()))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Navigation.update"});
    }
    for (const auto &actor : a_actors)
    {
        if (!math::is_finite(actor.position) || !math::is_finite(actor.destination) ||
            !(actor.speed > 0 && actor.speed <= 100))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Navigation.actor"});
        }
    }
    try
    {
        if (s.slots.empty())
        {
            if (!s.crowd.init(static_cast<int>(a_actors.size()), s.profile.radius, &s.mesh))
            {
                return Result<void>::failure({ErrorCategory::PlatformFailure, "Navigation.crowd"});
            }
            s.lastPositions.resize(a_actors.size());
            s.lastTargets.resize(a_actors.size());
            s.slots.assign(a_actors.size(), -1);
        }
        for (std::size_t i = 0; i < a_actors.size(); ++i)
        {
            auto &actor = a_actors[i];
            auto &slot = s.slots[i];
            // 位置を Script が上書きしたら、古い NavMesh 上の経路を再利用しない
            // 親の逆行列を経由した丸め誤差をワープと誤認しない
            const auto drift = actor.position - s.lastPositions[i];
            if (slot >= 0 && (actor.status != NavigationStatus::Moving || math::dot(drift, drift) > 1.0e-8f))
            {
                s.crowd.removeAgent(slot);
                slot = -1;
            }
            if (actor.status != NavigationStatus::Pending && actor.status != NavigationStatus::Moving)
            {
                continue;
            }
            if (slot >= 0 && actor.destination == s.lastTargets[i])
            {
                continue;
            }
            dtPolyRef goalRef = 0;
            coordinates target{};
            if (!s.search(actor.position, actor.destination, goalRef, target, nullptr))
            {
                actor.status = NavigationStatus::Unreachable;
                if (slot >= 0)
                {
                    s.crowd.removeAgent(slot);
                    slot = -1;
                }
                continue;
            }
            if (slot < 0)
            {
                dtCrowdAgentParams params{};
                params.radius = s.profile.radius;
                params.height = s.profile.height;
                params.maxSpeed = actor.speed;
                params.maxAcceleration = 8 * actor.speed;
                params.collisionQueryRange = 12 * params.radius;
                params.pathOptimizationRange = 30 * params.radius;
                params.separationWeight = 2.0f;
                params.updateFlags = DT_CROWD_ANTICIPATE_TURNS | DT_CROWD_OBSTACLE_AVOIDANCE |
                                     DT_CROWD_SEPARATION | DT_CROWD_OPTIMIZE_VIS | DT_CROWD_OPTIMIZE_TOPO;
                slot = s.crowd.addAgent(xyz(actor.position).data(), &params);
            }
            if (slot < 0 || !s.crowd.requestMoveTarget(slot, goalRef, target.data()))
            {
                return Result<void>::failure({ErrorCategory::PlatformFailure, "Navigation.move_target"});
            }
            s.lastTargets[i] = actor.destination;
            actor.status = NavigationStatus::Moving;
        }

        // フレームが長い時は一度の移動が壁や到着判定を飛び越えないよう分割する
        constexpr float k_timeStep = 1.0f / 30;
        float remaining = (std::min)(a_seconds, 1.0f);
        while (remaining > 0)
        {
            const auto seconds = (std::min)(remaining, k_timeStep);
            s.crowd.update(seconds, nullptr);
            remaining -= seconds;
            for (std::size_t i = 0; i < a_actors.size(); ++i)
            {
                auto &slot = s.slots[i];
                if (slot < 0)
                {
                    continue;
                }
                auto &actor = a_actors[i];
                const auto *agent = s.crowd.getAgent(slot);
                if (agent->state == DT_CROWDAGENT_STATE_INVALID || agent->targetState == DT_CROWDAGENT_TARGET_FAILED)
                {
                    actor.status = NavigationStatus::Unreachable;
                }
                else
                {
                    actor.position = point(agent->npos);
                    s.lastPositions[i] = actor.position;
                    const auto remainingDistance = actor.position - point(agent->targetPos);
                    const float tolerance = (std::max)(0.05f, 0.2f * s.profile.radius);
                    if (remainingDistance.x * remainingDistance.x + remainingDistance.z * remainingDistance.z <=
                            tolerance * tolerance && std::abs(remainingDistance.y) <= s.profile.maxStep + 0.1f)
                    {
                        actor.status = NavigationStatus::Arrived;
                    }
                }
                if (actor.status != NavigationStatus::Moving)
                {
                    s.crowd.removeAgent(slot);
                    slot = -1;
                }
            }
        }
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Navigation.update"});
    }
}
} // namespace cue
