#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <Foundation/GameInput.h>
#include <Foundation/Result.h>
#include <Math/Vector2.h>

namespace cue
{
/// @brief 更新ごとの Mouse 移動と Wheel 差分を Action に割り当てる
enum class GameMouseAxis : std::uint8_t
{
    DeltaX,
    DeltaY,
    WheelX,
    WheelY,
    Count
};

/// @brief 通信で保持する Controller Slot と物理入力の組。Slot 0 が設定上の Pad1
struct GamepadBinding final
{
    std::uint8_t slot = 0;
    GamepadControlCode control = GamepadControlCode::A;

    /// @brief 同じ Slot の同じ物理入力を重複登録しない
    bool operator==(const GamepadBinding &) const = default;
};

using inputActionControl = std::variant<GameKey, GameMouseButton, GameMouseAxis, GamepadBinding>;

/// @brief ABI 26 の入力プロファイル操作。番号は保存先ごとのプレイヤーが所有する
enum class InputProfileOperation : std::uint32_t { Load, Save, Reset };

/// @brief 一つの入力と各軸への寄与を保持する。寄与は軸ごとに [-1, 1]
/// Key / Button は保持中に寄与し、Mouse 軸では Pixel 数または Wheel の目盛数に掛ける
struct InputActionBinding final
{
    inputActionControl control;
    math::float2 contribution{1.0f, 0.0f};
};

/// @brief 一つの Action の更新結果。移動と Wheel は value にだけ寄与する
struct InputActionState final
{
    math::float2 value;
    bool isDown = false;
    bool wasPressed = false;
    bool wasReleased = false;
};

/// @brief ゲームが所有する設定から、共通の GameInputFrame を名前付き Action に変換する
/// OS や Editor に依存せず、同じ Snapshot を何度読んでも同じ結果を返す
/// 設定の変更と読み取りはゲーム側の Owner Thread で直列化する
class InputActionMap final
{
  public:
    /// @brief 一つの Action の設定を所有コピーで登録または置換する。空の Bindings は無効化を表す
    /// 不正な入力、重複、無効な寄与を拒否し、既存設定を保持する
    [[nodiscard]] Result<void> set_bindings(std::string_view a_action, std::span<const InputActionBinding> a_bindings);
    /// @brief 定数の入力割当を簡潔に宣言する。入力は呼出中だけ借用する
    [[nodiscard]] Result<void> set_bindings(std::string_view a_action,
                                            std::initializer_list<InputActionBinding> a_bindings);
    /// @brief 指定位置の入力だけを変更し、軸と寄与を保持する。失敗時は設定を保持する
    [[nodiscard]] Result<void> rebind(std::string_view a_action, std::size_t a_slot, inputActionControl a_control);
    /// @brief Action の軸と押下状態を返す。Capture が無効なら既知の Action はゼロになる
    /// 同方向の Key / Button / Controller Axis は最大の寄与を使い、Mouse 差分はこれに加算する
    /// 終始保持された入力があれば Action は保持を継続する。それ以外の押下・解放は両方記録できる
    [[nodiscard]] Result<InputActionState> read(std::string_view a_action, const GameInputFrame &a_input) const;

    /// @brief 設定保存時だけ既存の順序で Slot を借用する。Map の変更後は再取得する
    [[nodiscard]] const auto &bindings() const noexcept { return m_bindings; }

  private:
    std::map<std::string, std::vector<InputActionBinding>, std::less<>> m_bindings;
};
} // namespace cue
