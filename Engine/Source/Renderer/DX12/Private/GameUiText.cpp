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
    int x, y, w, h, left, top;
};
} // namespace
struct GameUiText::State final
{
    std::vector<unsigned char> bytes;
    FT_Library library = nullptr;
    FT_Face face = nullptr;
    hb_font_t *font = nullptr;
    hb_buffer_t *buffer = nullptr;
    std::vector<unsigned char> atlas = std::vector<unsigned char>(k_side * k_side);
    std::unordered_map<unsigned, Glyph> glyphs;
    int pixelWidth = 0, pixelHeight = 0;
    int x = 0, y = 0, row = 0;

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

    /// @brief 直前のグリフは即時に合成されるため、アトラスが満杯になればまとめて再利用できる
    const Glyph *lookup(unsigned a_id)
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
        if (x + w > static_cast<int>(k_side))
        {
            x = 0;
            y += row;
            row = 0;
        }
        if (y + h > static_cast<int>(k_side) || glyphs.size() >= 8192)
        {
            glyphs.clear();
            x = y = row = 0;
        }
        for (int i = 0; i < h && w; ++i)
        {
            std::copy_n(bit.buffer + i * bit.pitch, w, atlas.data() + (y + i) * k_side + x);
        }
        const auto it =
            glyphs.emplace(a_id, Glyph{x, y, w, h, face->glyph->bitmap_left, face->glyph->bitmap_top}).first;
        x += w;
        row = (std::max)(row, h);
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
    s.glyphs.clear();
    s.x = s.y = s.row = 0;
    s.pixelWidth = width;
    s.pixelHeight = height;
    return true;
}

bool GameUiText::draw(std::span<std::uint32_t> a_pixels, int a_width, int a_left, int a_top, int a_right, int a_bottom,
                      std::string_view a_text, bool a_center, bool a_mask)
{
    if (!m_state || !m_state->pixelHeight || a_width <= 0 || a_text.size() > 65536)
    {
        return false;
    }
    if (a_left >= a_right || a_top >= a_bottom)
    {
        return true;
    }
    auto &s = *m_state;
    hb_buffer_clear_contents(s.buffer);
    hb_buffer_add_utf8(s.buffer, a_text.data(), static_cast<int>(a_text.size()), 0, -1);
    hb_buffer_guess_segment_properties(s.buffer);
    hb_shape(s.font, s.buffer, nullptr, 0);
    if (!hb_buffer_allocation_successful(s.buffer))
    {
        return false;
    }
    unsigned n = 0;
    const auto infos = hb_buffer_get_glyph_infos(s.buffer, &n);
    const auto pos = hb_buffer_get_glyph_positions(s.buffer, nullptr);
    std::int64_t advance = 0;
    for (unsigned i = 0; i < n; ++i)
    {
        advance += pos[i].x_advance;
    }
    const int width = a_right - a_left;
    const auto height = static_cast<int>(a_pixels.size() / a_width);
    // 長い文字列でも合計幅をオーバーフローさせず、収まるときだけ中央に揃える
    int pen = a_left * 64;
    if (a_center && advance >= 0 && advance < width * 64)
    {
        pen += (width * 64 - static_cast<int>(advance)) / 2;
    }
    const auto &metrics = s.face->size->metrics;
    int base = (a_top + a_bottom) / 2 + static_cast<int>((metrics.ascender + metrics.descender) / 128);
    // 字形単位でアルファ合成し、描画領域外へは書き込まない
    for (unsigned i = 0; i < n && pen < a_right * 64; ++i)
    {
        const auto glyph = s.lookup(infos[i].codepoint);
        if (!glyph)
        {
            return false;
        }
        const int left = (pen + pos[i].x_offset + 32) / 64 + glyph->left;
        const int top = base - glyph->top - pos[i].y_offset / 64;
        for (int y = (std::max)({0, a_top, top}); y < (std::min)({height, a_bottom, top + glyph->h}); ++y)
        {
            for (int x = (std::max)({0, a_left, left}); x < (std::min)({a_width, a_right, left + glyph->w}); ++x)
            {
                const auto alpha = s.atlas[(glyph->y + y - top) * k_side + glyph->x + x - left];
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
        pen += pos[i].x_advance;
    }
    return true;
}
} // namespace cue::dx12
