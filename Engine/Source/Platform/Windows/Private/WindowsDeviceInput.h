#pragma once

#include <cstdint>
#include <vector>

#include <Foundation/Result.h>
#include <Platform/InputDevice.h>

struct tagRAWINPUT;
namespace cue
{
struct WindowsMessage;
namespace detail
{
/// @brief Raw Input の接続状態と入力を所有する。Window Owner Thread 専用
class WindowsDeviceInput final
{
  public:
    WindowsDeviceInput() = default;
    ~WindowsDeviceInput();
    WindowsDeviceInput(const WindowsDeviceInput &) = delete;
    WindowsDeviceInput &operator=(const WindowsDeviceInput &) = delete;

    [[nodiscard]] Result<void> start(void *a_window);
    void set_captured(bool a_isCaptured) noexcept;
    void handle(const WindowsMessage &a_message) noexcept;
    [[nodiscard]] Result<std::vector<InputDeviceFrame>> take_frames();

    // OS からの取得と入力の変換を分け、切断やハンドル再利用も単独で検証する
    void connect(void *a_device, std::uint32_t a_type);
    void disconnect(void *a_device) noexcept;
    void packet(const tagRAWINPUT &a_input);

  private:
    struct Device final
    {
        void *handle;
        std::uint64_t id;
        InputDeviceKind kind;
        bool didConnect = true;
        GameInputState state;
    };

    [[nodiscard]] Device *find(void *a_device) noexcept;
    void *m_window = nullptr;
    std::vector<Device> m_devices;
    std::uint64_t m_sequence = 0;
    bool m_isCaptured = false;
    bool m_failed = false;
};
} // namespace detail
} // namespace cue
