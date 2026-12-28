#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>

namespace cue::dx12
{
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
    /// @brief 指定した矩形でクリップし、左上原点の RGB 画素へ重ねる
    [[nodiscard]] bool draw(std::span<std::uint32_t> a_pixels, int a_width, int a_left, int a_top, int a_right,
                            int a_bottom, std::string_view a_text, bool a_center, bool a_mask = false);

  private:
    struct State;
    std::unique_ptr<State> m_state;
};
} // namespace cue::dx12
