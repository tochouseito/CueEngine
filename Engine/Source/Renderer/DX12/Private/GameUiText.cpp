#include "GameUiText.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <unordered_map>
#include <vector>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include <hb-ot.h>
#include <hb.h>

namespace cue::dx12
{
namespace
{
constexpr unsigned k_side = 1024;
struct Glyph final
{
    std::uint32_t offset;
    int w, h, left, top;
};
} // namespace
struct GameUiText::State final
{
    std::vector<unsigned char> bytes;
    FT_Library library = nullptr;
    FT_Face face = nullptr;
    hb_font_t *font = nullptr;
    hb_buffer_t *buffer = nullptr;
    std::vector<unsigned char> atlas;
    std::unordered_map<unsigned, Glyph> glyphs;
    int pixelWidth = 0, pixelHeight = 0;
    std::uint64_t generation = 1;

    void clear()
    {
        glyphs.clear();
        atlas.clear();
        ++generation;
    }

    template <class Visitor>
    bool visit(int a_left, int a_top, int a_right, int a_bottom, std::string_view a_text, bool a_center,
               bool a_immediate, Visitor a_visit);

    /// @brief 両ライブラリが借用している bytes は破棄処理が終わるまで有効
    ~State()
    {
        if (buffer)
        {
            hb_buffer_destroy(buffer);
        }
        if (font)
        {
            hb_font_destroy(font);
        }
        if (face)
        {
            FT_Done_Face(face);
        }
        if (library)
        {
            FT_Done_FreeType(library);
        }
    }

    /// @brief CPU で即時合成する場合だけ、行の途中で退避済みの字形を破棄できる
    const Glyph *lookup(unsigned a_id, bool a_immediate)
    {
        if (auto it = glyphs.find(a_id); it != glyphs.end())
        {
            return &it->second;
        }
        if (FT_Load_Glyph(face, a_id, FT_LOAD_RENDER | FT_LOAD_NO_BITMAP))
        {
            return nullptr;
        }
        const auto &bit = face->glyph->bitmap;
        if (bit.width > k_side || bit.rows > k_side || bit.pixel_mode != FT_PIXEL_MODE_GRAY)
        {
            return nullptr;
        }
        const auto w = static_cast<int>(bit.width);
        const auto h = static_cast<int>(bit.rows);
        // 1 字形の各行を密に並べ、次の字形を uint 境界から Upload できるようにする
        const auto bytesNeeded = (bit.width * bit.rows + 3u) & ~3u;
        if (atlas.size() + bytesNeeded > k_side * k_side || glyphs.size() >= 8192)
        {
            if (!a_immediate)
            {
                return nullptr;
            }
            clear();
        }
        const auto offset = static_cast<std::uint32_t>(atlas.size());
        atlas.resize(offset + bytesNeeded);
        for (int i = 0; i < h && w; ++i)
        {
            std::copy_n(bit.buffer + i * bit.pitch, w, atlas.data() + offset + i * w);
        }
        const auto it =
            glyphs.emplace(a_id, Glyph{offset, w, h, face->glyph->bitmap_left, face->glyph->bitmap_top}).first;
        return &it->second;
    }
};

GameUiText::GameUiText() = default;
GameUiText::~GameUiText() = default;

bool GameUiText::initialize(const std::filesystem::path &a_file)
{
    std::ifstream input(a_file, std::ios::binary | std::ios::ate);
    const std::streamoff length = input.tellg();
    if (length <= 0 || length > (64 << 20))
    {
        return false;
    }
    auto s = std::make_unique<State>();
    s->bytes.resize(static_cast<std::size_t>(length));
    auto data = reinterpret_cast<char *>(s->bytes.data());
    if (!input.seekg(0).read(data, length) || FT_Init_FreeType(&s->library) ||
        FT_New_Memory_Face(s->library, s->bytes.data(), static_cast<FT_Long>(length), 0, &s->face))
    {
        return false;
    }
    // 可変フォントの先頭ウェイトが細すぎるため、両側で同じ標準ウェイトを指定する
    FT_Fixed weight = 400 * 65536;
    if (FT_HAS_MULTIPLE_MASTERS(s->face))
    {
        FT_Set_Var_Design_Coordinates(s->face, 1, &weight);
    }
    auto blob = hb_blob_create(data, static_cast<unsigned>(length), HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    auto face = hb_face_create(blob, 0);
    s->font = hb_font_create(face);
    hb_face_destroy(face);
    hb_blob_destroy(blob);
    hb_ot_font_set_funcs(s->font);
    const hb_variation_t variation{HB_TAG('w', 'g', 'h', 't'), 400.0f};
    hb_font_set_variations(s->font, &variation, 1);
    s->buffer = hb_buffer_create();
    if (!hb_buffer_allocation_successful(s->buffer) || !hb_face_get_glyph_count(hb_font_get_face(s->font)))
    {
        return false;
    }
    if (m_state)
    {
        s->generation = m_state->generation + 1;
    }
    m_state = std::move(s);
    return true;
}

bool GameUiText::set_pixel_size(int a_width64, int a_height64)
{
    if (!m_state || a_width64 < 1 || a_height64 < 1 || a_width64 > int(k_side * 64) || a_height64 > int(k_side * 64))
    {
        return false;
    }
    auto &s = *m_state;
    // 組版は端数を維持し、字形だけを最も近い画素サイズで再利用する
    hb_font_set_scale(s.font, a_width64, a_height64);
    const auto width = (std::max)(1, (a_width64 + 32) / 64);
    const auto height = (std::max)(1, (a_height64 + 32) / 64);
    if (s.pixelWidth == width && s.pixelHeight == height)
    {
        return true;
    }
    // ファイルと Face は保持し、同じ Glyph ID が旧サイズの Bitmap を指さないようにする
    s.pixelWidth = s.pixelHeight = 0;
    if (FT_Set_Pixel_Sizes(s.face, width, height))
    {
        return false;
    }
    s.clear();
    s.pixelWidth = width;
    s.pixelHeight = height;
    return true;
}

std::span<const std::byte> GameUiText::atlas() const
{
    return m_state ? std::as_bytes(std::span{m_state->atlas}) : std::span<const std::byte>{};
}

std::size_t GameUiText::atlas_capacity_bytes() const
{
    return m_state ? m_state->atlas.capacity() : 0;
}

std::uint64_t GameUiText::generation() const
{
    return m_state ? m_state->generation : 0;
}

void GameUiText::clear_atlas()
{
    if (m_state)
    {
        m_state->clear();
    }
}

template <class Visitor>
bool GameUiText::State::visit(int a_left, int a_top, int a_right, int a_bottom, std::string_view a_text, bool a_center,
                              bool a_immediate, Visitor a_visit)
{
    if (!pixelHeight || a_text.size() > 65536)
    {
        return false;
    }
    if (a_left >= a_right || a_top >= a_bottom)
    {
        return true;
    }
    hb_buffer_clear_contents(buffer);
    hb_buffer_add_utf8(buffer, a_text.data(), static_cast<int>(a_text.size()), 0, -1);
    hb_buffer_guess_segment_properties(buffer);
    hb_shape(font, buffer, nullptr, 0);
    if (!hb_buffer_allocation_successful(buffer))
    {
        return false;
    }
    unsigned n = 0;
    const auto infos = hb_buffer_get_glyph_infos(buffer, &n);
    const auto pos = hb_buffer_get_glyph_positions(buffer, nullptr);
    std::int64_t advance = 0;
    for (unsigned i = 0; i < n; ++i)
    {
        advance += pos[i].x_advance;
    }
    const int width = a_right - a_left;
    // 長い文字列でも合計幅をオーバーフローさせず、収まるときだけ中央に揃える
    int pen = a_left * 64;
    if (a_center && advance >= 0 && advance < width * 64)
    {
        pen += (width * 64 - static_cast<int>(advance)) / 2;
    }
    const auto &metrics = face->size->metrics;
    int base = (a_top + a_bottom) / 2 + static_cast<int>((metrics.ascender + metrics.descender) / 128);
    // 描画先でクリップし、字形の先頭アドレスも同じだけ移動する
    for (unsigned i = 0; i < n && pen < a_right * 64; ++i)
    {
        const auto glyph = lookup(infos[i].codepoint, a_immediate);
        if (!glyph)
        {
            return false;
        }
        const int left = (pen + pos[i].x_offset + 32) / 64 + glyph->left;
        const int top = base - glyph->top - pos[i].y_offset / 64;
        const int x = (std::max)(a_left, left);
        const int y = (std::max)(a_top, top);
        const int w = (std::min)(a_right, left + glyph->w) - x;
        const int h = (std::min)(a_bottom, top + glyph->h) - y;
        if (w > 0 && h > 0)
        {
            const auto offset = glyph->offset + (y - top) * glyph->w + (x - left);
            a_visit(GameUiGlyph{x, y, w, h, offset, static_cast<std::uint32_t>(glyph->w)});
        }
        pen += pos[i].x_advance;
    }
    return true;
}

bool GameUiText::layout(std::vector<GameUiGlyph> &a_glyphs, int a_left, int a_top, int a_right, int a_bottom,
                        std::string_view a_text, bool a_center)
{
    return m_state && m_state->visit(a_left, a_top, a_right, a_bottom, a_text, a_center, false,
                                     [&](GameUiGlyph a_glyph) { a_glyphs.push_back(a_glyph); });
}

bool GameUiText::draw(std::span<std::uint32_t> a_pixels, int a_width, int a_left, int a_top, int a_right, int a_bottom,
                      std::string_view a_text, bool a_center, bool a_mask)
{
    if (!m_state || a_width <= 0)
    {
        return false;
    }
    const auto height = static_cast<int>(a_pixels.size() / a_width);
    return m_state->visit(
        a_left, a_top, a_right, a_bottom, a_text, a_center, true,
        [&](const GameUiGlyph &g)
        {
            for (int y = (std::max)(0, g.y); y < (std::min)(height, g.y + g.height); ++y)
            {
                for (int x = (std::max)(0, g.x); x < (std::min)(a_width, g.x + g.width); ++x)
                {
                    const auto alpha = m_state->atlas[g.offset + (y - g.y) * g.pitch + (x - g.x)];
                    auto &dst = a_pixels[y * a_width + x];
                    if (a_mask)
                    {
                        // 連結文字の重なりも被覆率として残す。着色は描画時に GPU で行う
                        dst = alpha + (dst * (255 - alpha) + 127) / 255;
                        continue;
                    }
                    const auto mix = [&](unsigned a_shift, unsigned a_target)
                    { return ((((dst >> a_shift) & 255u) * (255 - alpha) + a_target * alpha + 127) / 255) << a_shift; };
                    dst = mix(16, 245) | mix(8, 249) | mix(0, 252);
                }
            }
        });
}
} // namespace cue::dx12
