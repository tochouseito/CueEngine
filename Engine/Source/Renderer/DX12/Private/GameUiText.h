#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace cue::dx12
{
/// @brief クリップ済みの描画矩形と、対応する先頭画素のバイト位置、字形の行間隔
struct GameUiGlyph final
{
    int x, y, width, height;
    std::uint32_t offset, pitch;
};

/// @brief 描画スレッドごとにフォントを所有し、表示に必要なグリフだけを再利用する
class GameUiText final
{
  public:
    /// @brief 初回の描画時にフォントを読み込む
    GameUiText();
    /// @brief 参照されるフォントデータを最後に解放する
    ~GameUiText();
    /// @brief 同じフォントで組版と描画を行う。失敗時は呼出元で代替表示を行う
    [[nodiscard]] bool initialize(const std::filesystem::path &a_file);
    /// @brief 出力倍率が変わったときだけ組版と字形の画素寸法を更新する。入力単位は 1/64 画素
    [[nodiscard]] bool set_pixel_size(int a_width64, int a_height64);
    /// @brief 同じ世代の組版結果からのみ参照できる 8 bit 被覆率。末尾にのみ字形を追加する
    [[nodiscard]] std::span<const std::byte> atlas() const;
    [[nodiscard]] std::size_t atlas_capacity_bytes() const;
    [[nodiscard]] std::uint64_t generation() const;
    /// @brief 新しい画面を先頭から組み直す際に、古い字形の位置をまとめて無効化する
    void clear_atlas();
    /// @brief 描画順に字形を列挙する。満杯なら先行する部品の参照を壊さず false を返す
    [[nodiscard]] bool layout(std::vector<GameUiGlyph> &a_glyphs, int a_left, int a_top, int a_right, int a_bottom,
                              std::string_view a_text, bool a_center);
    /// @brief 指定した矩形でクリップし、左上原点の RGB 画素へ重ねる
    [[nodiscard]] bool draw(std::span<std::uint32_t> a_pixels, int a_width, int a_left, int a_top, int a_right,
                            int a_bottom, std::string_view a_text, bool a_center, bool a_mask = false);

  private:
    struct State;
    std::unique_ptr<State> m_state;
};
} // namespace cue::dx12
