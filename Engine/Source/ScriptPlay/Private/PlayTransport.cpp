#include <ScriptPlay/PlayClient.h>
#include <ScriptPlay/PlayServer.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <Assets/AssetCatalog.h>
#include <Assets/BuiltinMesh.h>
#include <Assets/EffectAsset.h>
#include <Assets/ModelAsset.h>
#include <Assets/TextureData.h>
#include <Foundation/DisplaySettingsFormat.h>
#include <Foundation/Uuid.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Math/Projection.h>
#include <Math/Vector2.h>
#include <RenderData/AnimationController.h>
#include <Scene/Scene.h>
#include <Scene/SceneObjectKey.h>

#include "PlayProtocol.h"

namespace cue
{
namespace
{
constexpr std::uint32_t k_inputSchema = 1;
constexpr std::uint32_t k_animationBlendFlag = 16u;
constexpr std::uint32_t k_animationStateFlag = 32u;
// 1 回の通知を Pipe の送信予算より小さくし、停止や View の応答を優先する
constexpr std::size_t k_logBatchLimit = 16;
constexpr std::size_t k_logHistoryLimit = 128;
constexpr std::array<std::string_view, 4> k_logLevels{"Info", "Warning", "Error", "Fatal"};
constexpr std::wstring_view k_inputPipeSuffixWide = L".input";
constexpr std::string_view k_inputPipeSuffix = ".input";
constexpr std::size_t k_headerBytes = 32;
// Start の Scene 本文を全量転送し、別の要求も同じ Queue に保持できるよう余裕を設ける
constexpr std::size_t k_maxMessageBytes = Scene::k_maxFileBytes + 1024 * 1024;
constexpr std::size_t k_maxQueueBytes = k_maxMessageBytes + 3 * 1024 * 1024;
// 空文字列と省略値を含む最短の Wire 形式。残り Bytes から要素数の妥当性を確認する
constexpr std::size_t k_minViewObjectBytes = 23 * sizeof(std::uint32_t);
constexpr std::size_t k_minViewTransformBytes = 11 * sizeof(std::uint32_t);
constexpr std::size_t k_viewPointLightBytes = 9 * sizeof(std::uint32_t);
constexpr std::size_t k_viewSpotLightBytes = 14 * sizeof(std::uint32_t);
constexpr std::size_t k_viewEffectBytes = (26 + 14 + 20 + 8 + 23) * sizeof(std::uint32_t);
constexpr std::uint64_t k_startTimeoutMs = 15000;
// 独立 Window は Ready の前に初回 Shader と表示用 Graph も準備する
constexpr std::uint64_t k_windowStartTimeoutMs = 90000;
constexpr std::uint64_t k_stopTimeoutMs = 2000;
constexpr std::uint64_t k_debugWaitTimeoutMs = 120000;
std::atomic<std::uint64_t> g_nextSession = 1;

enum class Message : std::uint32_t
{
    Start = 1,
    Stop = 2,
    SetProperty = 3,
    ContinueDebug = 4,
    RequestView = 5,
    SetTransform = 6,
    Input = 7,
    Display = 8,
    Hardware = 9,
    Reload = 10,
    Types = 101,
    Ready = 102,
    Ack = 103,
    Error = 104,
    DebugWaiting = 105,
    View = 106,
    TransformAck = 107,
    ScriptLog = 108,
    ReloadRejected = 109
};

/// @brief Win32 Handle の一意所有。所有 Job の Close は子 Process の回収にもなる
struct Handle final
{
    HANDLE value = nullptr;
    /// @brief 空の Handle を作る
    Handle() = default;
    /// @brief OS の生成成功値を受け取る
    explicit Handle(HANDLE a_value) : value(a_value)
    {
    }
    /// @brief OS の参照を閉じる
    ~Handle()
    {
        reset();
    }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    /// @brief 所有権を移す
    Handle(Handle &&a_other) noexcept : value(std::exchange(a_other.value, nullptr))
    {
    }
    /// @brief 旧 Handle を閉じて所有権を移す
    Handle &operator=(Handle &&a_other) noexcept
    {
        if (this != &a_other)
        {
            reset();
            value = std::exchange(a_other.value, nullptr);
        }
        return *this;
    }
    /// @brief 有効な参照だけを閉じる
    void reset() noexcept
    {
        if (value && value != INVALID_HANDLE_VALUE)
        {
            CloseHandle(value);
        }
        value = nullptr;
    }
};

/// @brief 通信失敗に共通の操作名と Native Code を付ける
Error transport_error(const char *a_operation)
{
    return {ErrorCategory::PlatformFailure, a_operation, GetLastError()};
}

/// @brief Protocol の整数を Little Endian で所有 Buffer へ書く
struct Writer final
{
    std::vector<std::uint8_t> bytes;
    /// @brief 32 bit 値を書き込む
    void u32(std::uint32_t a_value)
    {
        for (unsigned shift = 0; shift < 32; shift += 8)
        {
            bytes.push_back(static_cast<std::uint8_t>(a_value >> shift));
        }
    }
    /// @brief 64 bit 値を書き込む
    void u64(std::uint64_t a_value)
    {
        for (unsigned shift = 0; shift < 64; shift += 8)
        {
            bytes.push_back(static_cast<std::uint8_t>(a_value >> shift));
        }
    }
    /// @brief Float の bit 表現を固定幅の Little Endian 値へする
    void real(float a_value)
    {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &a_value, sizeof(bits));
        u32(bits);
    }
    /// @brief 照明で共有する位置や RGB を C++ の Padding に依存せず書く
    void vector3(const math::float3 &a_value)
    {
        real(a_value.x);
        real(a_value.y);
        real(a_value.z);
    }
    /// @brief 各機能のフラグと理由だけを書き、ネイティブ構造体のサイズや配置を共有しない
    [[nodiscard]] bool hardware(const HardwareSnapshot &a_hardware)
    {
        u32(static_cast<std::uint32_t>(a_hardware.features.size()));
        for (const auto &entry : a_hardware.features)
        {
            if (entry.reason >= HardwareReason::Count)
            {
                return false;
            }
            u32((entry.isSupported ? 1u : 0u) | (entry.isAvailable ? 2u : 0u) |
                (entry.isRequested ? 4u : 0u) | (entry.isEnabled ? 8u : 0u));
            u32(static_cast<std::uint32_t>(entry.reason));
        }
        return true;
    }
    /// @brief 配列の要素と固定幅の差分だけを書き、GameInputFrame の ABI に依存しない
    void input(const GameInputFrame &a_input)
    {
        u32((a_input.isCaptured ? 1u : 0u) | (a_input.didReset ? 2u : 0u) | (a_input.hasPointer ? 4u : 0u) |
            (a_input.hasPointerPress ? 8u : 0u));
        for (const auto flags : a_input.keys)
        {
            u32(flags);
        }
        for (const auto flags : a_input.buttons)
        {
            u32(flags);
        }
        u32(std::bit_cast<std::uint32_t>(a_input.mouseDeltaX));
        u32(std::bit_cast<std::uint32_t>(a_input.mouseDeltaY));
        u32(std::bit_cast<std::uint32_t>(a_input.wheelX));
        u32(std::bit_cast<std::uint32_t>(a_input.wheelY));
        real(a_input.pointerX);
        real(a_input.pointerY);
        real(a_input.pointerPressX);
        real(a_input.pointerPressY);
        for (const auto &pad : a_input.gamepads)
        {
            u32(pad.isConnected ? 1u : 0u);
            for (const auto flags : pad.buttons)
            {
                u32(flags);
            }
            for (const auto axis : pad.axes)
            {
                real(axis);
            }
        }
    }
    /// @brief Matrix の要素を行優先で書き、C++ の Padding を Protocol に含めない
    void matrix(const math::float4x4 &a_value)
    {
        for (const auto &row : a_value.values)
            for (const auto value : row)
            {
                real(value);
            }
    }
    /// @brief Local Transform を S / R / T の値として複写する
    void transform(const math::floatTransform &a_value)
    {
        real(a_value.position.x);
        real(a_value.position.y);
        real(a_value.position.z);
        real(a_value.rotation.x);
        real(a_value.rotation.y);
        real(a_value.rotation.z);
        real(a_value.rotation.w);
        real(a_value.scale.x);
        real(a_value.scale.y);
        real(a_value.scale.z);
    }
    /// @brief 長さ付き UTF-8 文字列を書き込む
    void text(std::string_view a_value)
    {
        u32(static_cast<std::uint32_t>(a_value.size()));
        bytes.insert(bytes.end(), a_value.begin(), a_value.end());
    }
    /// @brief 型ごとの値を Length 付きの固定 Protocol で書く
    void property(const ScriptPropertyValue &a_value)
    {
        text(a_value.propertyId);
        u32(static_cast<std::uint32_t>(a_value.kind));
        std::uint64_t bits = 0;
        std::memcpy(&bits, &a_value.number, sizeof(bits));
        u64(bits);
        u32(a_value.boolean ? 1 : 0);
        if (a_value.kind != ScriptPropertyKind::Number && a_value.kind != ScriptPropertyKind::Boolean)
        {
            if (const auto count = script_vector_size(a_value.kind); count != 0)
            {
                for (std::size_t index = 0; index < count; ++index)
                {
                    real(a_value.vector[index]);
                }
            }
            else
            {
                text(a_value.text);
            }
        }
    }
};

/// @brief 境界外 Read をせず Protocol を解釈する。失敗後の値は公開しない
struct Reader final
{
    const std::uint8_t *data;
    std::size_t size;
    std::size_t offset = 0;
    bool valid = true;
    /// @brief 32 bit 値を読む
    std::uint32_t u32()
    {
        if (!valid || size - offset < 4)
        {
            valid = false;
            return 0;
        }
        std::uint32_t value = 0;
        for (unsigned shift = 0; shift < 32; shift += 8)
        {
            value |= static_cast<std::uint32_t>(data[offset++]) << shift;
        }
        return value;
    }
    /// @brief 64 bit 値を読む
    std::uint64_t u64()
    {
        const auto low = u32();
        const auto high = u32();
        return low | (static_cast<std::uint64_t>(high) << 32);
    }
    /// @brief 機能数の相違と未定義の理由やフラグを拒否し、部分的な更新を防ぐ
    [[nodiscard]] HardwareSnapshot hardware()
    {
        HardwareSnapshot snapshot;
        if (u32() != snapshot.features.size())
        {
            valid = false;
            return {};
        }
        for (auto &entry : snapshot.features)
        {
            const auto flags = u32();
            const auto reason = static_cast<HardwareReason>(u32());
            if (!valid || flags > 15u || reason >= HardwareReason::Count)
            {
                valid = false;
                return {};
            }
            entry = {(flags & 1u) != 0, (flags & 2u) != 0, (flags & 4u) != 0, (flags & 8u) != 0, reason};
        }
        return snapshot;
    }
    /// @brief 選択済み入力 Schema の固定長 Payload だけを解釈し、予約ビットを拒否する
    GameInputFrame input()
    {
        GameInputFrame input;
        const auto capture = u32();
        input.isCaptured = (capture & 1u) != 0;
        input.didReset = (capture & 2u) != 0;
        input.hasPointer = (capture & 4u) != 0;
        input.hasPointerPress = (capture & 8u) != 0;
        valid = valid && capture <= 15u && (!(input.hasPointer || input.hasPointerPress) || input.isCaptured);
        const auto readFlags = [&]<typename T>(T &a_values)
        {
            for (auto &flags : a_values)
            {
                const auto value = u32();
                valid = valid && value <= (k_inputDown | k_inputPressed | k_inputReleased);
                flags = static_cast<std::uint8_t>(value);
            }
        };
        readFlags(input.keys);
        readFlags(input.buttons);
        input.mouseDeltaX = std::bit_cast<std::int32_t>(u32());
        input.mouseDeltaY = std::bit_cast<std::int32_t>(u32());
        input.wheelX = std::bit_cast<std::int32_t>(u32());
        input.wheelY = std::bit_cast<std::int32_t>(u32());
        input.pointerX = real();
        input.pointerY = real();
        input.pointerPressX = real();
        input.pointerPressY = real();
        for (auto &pad : input.gamepads)
        {
            const auto connected = u32();
            pad.isConnected = connected != 0;
            valid = valid && connected <= 1 && (!pad.isConnected || input.isCaptured);
            readFlags(pad.buttons);
            for (std::size_t index = 0; index < pad.axes.size(); ++index)
            {
                const auto axis = real();
                const auto lower = index < 4 ? -1.0f : 0.0f;
                pad.axes[index] = axis;
                valid = valid && axis >= lower && axis <= 1.0f && (pad.isConnected || axis == 0.0f);
            }
        }
        valid = valid && input.pointerX >= 0.0f && input.pointerX <= 1.0f &&
                input.pointerY >= 0.0f && input.pointerY <= 1.0f &&
                input.pointerPressX >= 0.0f && input.pointerPressX <= 1.0f &&
                input.pointerPressY >= 0.0f && input.pointerPressY <= 1.0f &&
                (!input.hasPointerPress || input.was_pressed(GameMouseButton::Left));
        return input;
    }
    /// @brief Float を固定幅で読み、NaN / Inf を境界で拒否する
    float real()
    {
        const auto bits = u32();
        float value = 0;
        std::memcpy(&value, &bits, sizeof(value));
        if (!std::isfinite(value))
        {
            valid = false;
        }
        return value;
    }
    /// @brief 照明用の各成分を Float の境界検証付きで読む
    math::float3 vector3()
    {
        return {real(), real(), real()};
    }
    /// @brief 行優先の Matrix を読み、World / View の affine 条件も確認する
    math::float4x4 matrix()
    {
        math::float4x4 value;
        for (auto &row : value.values)
            for (auto &element : row)
            {
                element = real();
            }
        if (value.values[0][3] != 0 || value.values[1][3] != 0 || value.values[2][3] != 0 || value.values[3][3] != 1)
        {
            valid = false;
        }
        return value;
    }
    /// @brief 無効な Quaternion・非有限値・行列化の Overflow を公開しない
    math::floatTransform transform()
    {
        math::floatTransform value;
        value.position = {real(), real(), real()};
        value.rotation = {real(), real(), real(), real()};
        value.scale = {real(), real(), real()};
        if (!value.to_matrix().has_value())
        {
            valid = false;
        }
        return value;
    }
    /// @brief 上限付き文字列を複写する。空文字列の許可は利用側で判断する
    std::string text(std::size_t a_limit = 4096)
    {
        const auto count = u32();
        if (!valid || count > a_limit || count > size - offset)
        {
            valid = false;
            return {};
        }
        std::string value(reinterpret_cast<const char *>(data + offset), count);
        offset += count;
        if ((!value.empty() && !is_valid_utf8_text(value)))
        {
            valid = false;
        }
        return value;
    }
    /// @brief 既知の型と有限値だけを受け取る
    ScriptPropertyValue property()
    {
        ScriptPropertyValue value;
        value.propertyId = text(128);
        value.kind = static_cast<ScriptPropertyKind>(u32());
        const auto bits = u64();
        std::memcpy(&value.number, &bits, sizeof(bits));
        const auto boolean = u32();
        value.boolean = boolean != 0;
        if (value.kind != ScriptPropertyKind::Number && value.kind != ScriptPropertyKind::Boolean)
        {
            if (const auto count = script_vector_size(value.kind); count != 0)
            {
                for (std::size_t index = 0; index < count; ++index)
                {
                    value.vector[index] = real();
                }
            }
            else
            {
                value.text = text(k_maxScriptPropertyTextBytes);
            }
        }
        if (boolean > 1 || !is_valid_script_property_value(value))
        {
            valid = false;
        }
        return value;
    }
    /// @brief 不正値と余剰 Payload がないことを確認する
    bool complete() const noexcept
    {
        return valid && offset == size;
    }
};

struct Packet final
{
    Message kind;
    std::uint64_t request = 0;
    std::vector<std::uint8_t> payload;
};

/// @brief Named Pipe を非待機で進める。送受信の所有 Buffer は上限を設けて保持する
struct Endpoint final
{
    Handle pipe;
    bool isConnected = false;
    bool isParent = false;
    bool isClosed = false;
    bool isWriteClosed = false;
    DWORD expectedPeerProcess = 0;
    std::uint64_t session = 0;
    std::vector<std::uint8_t> incoming;
    std::vector<std::uint8_t> outgoing;
    std::size_t sent = 0;
    // 送信済み領域を詰めた後も、要求の末尾が Pipe に届いたか判定できるようにする
    std::uint64_t bytesWritten = 0;
    // 今回の pump で受信が進み、まだ本文を組み立てている View の要求 ID
    std::uint64_t partialViewProgress = 0;

    /// @brief Header と Payload を一つの送信 Queue に積む。容量不足では Queue を変更しない
    Result<void> queue(Message a_kind, std::uint64_t a_request, const Writer &a_payload)
    {
        if (a_payload.bytes.size() > k_maxMessageBytes ||
            outgoing.size() - sent + k_headerBytes + a_payload.bytes.size() > k_maxQueueBytes)
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Play.queue_limit"});
        Writer header;
        header.u32(play_protocol::k_magic);
        header.u32(play_protocol::k_version);
        header.u32(static_cast<std::uint32_t>(a_kind));
        header.u32(static_cast<std::uint32_t>(a_payload.bytes.size()));
        header.u64(session);
        header.u64(a_request);
        if (sent)
        {
            outgoing.erase(outgoing.begin(), outgoing.begin() + static_cast<std::ptrdiff_t>(sent));
            sent = 0;
        }
        // 先に容量を確保し、途中確保失敗で Protocol の半端な Header を残さない
        outgoing.reserve(outgoing.size() + header.bytes.size() + a_payload.bytes.size());
        outgoing.insert(outgoing.end(), header.bytes.begin(), header.bytes.end());
        outgoing.insert(outgoing.end(), a_payload.bytes.begin(), a_payload.bytes.end());
        return Result<void>::success();
    }

    /// @brief 停止要求も通常の送信順序を守り、未接続と残りのデータは次の pump に任せる
    Result<void> flush_output()
    {
        if (!isConnected)
        {
            return Result<void>::success();
        }
        // PIPE_NOWAIT の Write は空き容量ぶんだけ進む。UI Thread で Pipe 排出を待たない
        for (std::size_t budget = 0; !isClosed && !isWriteClosed && sent < outgoing.size() && budget < 256 * 1024;)
        {
            DWORD written = 0;
            const auto count = static_cast<DWORD>(std::min<std::size_t>(outgoing.size() - sent, 65536));
            if (!WriteFile(pipe.value, outgoing.data() + sent, count, &written, nullptr))
            {
                const auto error = GetLastError();
                if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED || error == ERROR_NO_DATA)
                {
                    // 書込不能でも、反対方向の応答は EOF まで回収する
                    isWriteClosed = true;
                    break;
                }
                if (error == ERROR_PIPE_BUSY)
                {
                    break;
                }
                return Result<void>::failure(transport_error("Play.write"));
            }
            if (written == 0)
            {
                break;
            }
            sent += written;
            bytesWritten += written;
            budget += written;
        }
        if (sent == outgoing.size())
        {
            outgoing.clear();
            sent = 0;
        }
        return Result<void>::success();
    }

    /// @brief 到着済み Message だけを回収する。一回の呼出しで無制限に CPU を占有しない
    Result<std::vector<Packet>> pump()
    {
        partialViewProgress = 0;
        if (!isClosed && !isConnected && isParent)
        {
            const auto connected = ConnectNamedPipe(pipe.value, nullptr);
            const auto error = connected ? ERROR_SUCCESS : GetLastError();
            if (connected || error == ERROR_PIPE_CONNECTED || error == ERROR_NO_DATA)
            {
                isConnected = true;
                isWriteClosed = error == ERROR_NO_DATA;
                ULONG peer = 0;
                const bool hasPeer = GetNamedPipeClientProcessId(pipe.value, &peer) != FALSE;
                // 終了済み Client は PID の照会が失敗し得るが、残った応答を EOF まで検証する
                if ((hasPeer && peer != expectedPeerProcess) || (!hasPeer && error != ERROR_NO_DATA))
                {
                    return Result<std::vector<Packet>>::failure({ErrorCategory::InvalidArgument, "Play.peer_process"});
                }
            }
            else if (error == ERROR_PIPE_LISTENING)
            {
                return Result<std::vector<Packet>>::success({});
            }
            else
            {
                return Result<std::vector<Packet>>::failure(transport_error("Play.connect"));
            }
        }
        if (!isConnected)
        {
            return Result<std::vector<Packet>>::success({});
        }
        auto flushed = flush_output();
        if (!flushed.has_value())
        {
            return Result<std::vector<Packet>>::failure(*flushed.try_error());
        }
        const auto buffered = incoming.size();
        for (std::size_t budget = 0; !isClosed && budget < 256 * 1024;)
        {
            DWORD available = 0;
            if (!PeekNamedPipe(pipe.value, nullptr, 0, nullptr, &available, nullptr))
            {
                if (GetLastError() == ERROR_BROKEN_PIPE || GetLastError() == ERROR_PIPE_NOT_CONNECTED)
                {
                    isClosed = true;
                    break;
                }
                return Result<std::vector<Packet>>::failure(transport_error("Play.peek"));
            }
            if (!available)
            {
                break;
            }
            const auto count = std::min<DWORD>(available, 65536);
            if (incoming.size() + count > k_maxQueueBytes)
            {
                return Result<std::vector<Packet>>::failure({ErrorCategory::InvalidArgument, "Play.input_limit"});
            }
            const auto previous = incoming.size();
            incoming.resize(previous + count);
            DWORD received = 0;
            if (!ReadFile(pipe.value, incoming.data() + previous, count, &received, nullptr))
            {
                incoming.resize(previous);
                const auto error = GetLastError();
                if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED)
                {
                    isClosed = true;
                    break;
                }
                if (error == ERROR_NO_DATA)
                {
                    break;
                }
                return Result<std::vector<Packet>>::failure(transport_error("Play.read"));
            }
            incoming.resize(previous + received);
            budget += received;
            if (!received)
            {
                break;
            }
        }
        std::vector<Packet> packets;
        std::size_t consumed = 0;
        while (incoming.size() - consumed >= k_headerBytes && packets.size() < 256)
        {
            Reader header{incoming.data() + consumed, k_headerBytes};
            const auto magic = header.u32();
            const auto version = header.u32();
            const auto kind = static_cast<Message>(header.u32());
            const auto length = header.u32();
            const auto id = header.u64();
            const auto request = header.u64();
            if (magic != play_protocol::k_magic || version != play_protocol::k_version || id != session ||
                length > k_maxMessageBytes)
            {
                return Result<std::vector<Packet>>::failure({ErrorCategory::InvalidArgument, "Play.header"});
            }
            if (incoming.size() - consumed - k_headerBytes < length)
            {
                // 大きな Snapshot は複数回に分かれる。無関係なログや同じ断片の再検査では延長しない。
                if (kind == Message::View && incoming.size() > buffered)
                {
                    partialViewProgress = request;
                }
                break;
            }
            const auto begin = incoming.begin() + static_cast<std::ptrdiff_t>(consumed + k_headerBytes);
            packets.push_back({kind, request, std::vector<std::uint8_t>(begin, begin + length)});
            consumed += k_headerBytes + length;
        }
        incoming.erase(incoming.begin(), incoming.begin() + static_cast<std::ptrdiff_t>(consumed));
        if (isClosed && !incoming.empty() && packets.size() < 256)
        {
            return Result<std::vector<Packet>>::failure({ErrorCategory::InvalidArgument, "Play.truncated_message"});
        }
        return Result<std::vector<Packet>>::success(std::move(packets));
    }
};

/// @brief Windows の引数規則に従い、埋め込み引用符と末尾 Backslash を Escape する
std::wstring quote(std::wstring_view a_value)
{
    std::wstring output = L"\"";
    std::size_t slashes = 0;
    for (const auto c : a_value)
    {
        if (c == L'\\')
        {
            ++slashes;
            continue;
        }
        output.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        output += c;
    }
    output.append(slashes * 2, L'\\');
    output += L'"';
    return output;
}

/// @brief 子が返した Metadata を DLL と独立した値へ変換する
Result<std::vector<ScriptTypeDescriptor>> read_types(Reader &a_reader)
{
    const auto count = a_reader.u32();
    if (count > 256)
    {
        return Result<std::vector<ScriptTypeDescriptor>>::failure({ErrorCategory::InvalidArgument, "Play.type_limit"});
    }
    std::vector<ScriptTypeDescriptor> types;
    std::unordered_set<std::string> typeIds;
    for (std::uint32_t index = 0; index < count && a_reader.valid; ++index)
    {
        ScriptTypeDescriptor type;
        type.typeId = a_reader.text(128);
        type.displayName = a_reader.text(256);
        type.schemaVersion = a_reader.u32();
        const auto properties = a_reader.u32();
        if (properties > 64 || type.typeId.empty() || type.displayName.empty() || type.schemaVersion == 0)
            return Result<std::vector<ScriptTypeDescriptor>>::failure(
                {ErrorCategory::InvalidArgument, "Play.type_descriptor"});
        for (std::uint32_t property = 0; property < properties && a_reader.valid; ++property)
        {
            auto value = a_reader.property();
            auto name = a_reader.text(256);
            const auto editable = a_reader.u32();
            const auto persistent = a_reader.u32();
            if (editable > 1 || persistent > 1)
            {
                return Result<std::vector<ScriptTypeDescriptor>>::failure(
                    {ErrorCategory::InvalidArgument, "Play.property_access"});
            }
            ScriptPropertyDescriptor descriptor{std::move(value.propertyId), std::move(name), value.kind, value.number,
                value.boolean, {editable != 0, persistent != 0}, std::move(value.text), value.vector};
            descriptor.range.minimum = std::bit_cast<double>(a_reader.u64());
            descriptor.range.maximum = std::bit_cast<double>(a_reader.u64());
            const auto integer = a_reader.u32();
            const auto hidden = a_reader.u32();
            if (integer > 1 || hidden > 1)
                return Result<std::vector<ScriptTypeDescriptor>>::failure(
                    {ErrorCategory::InvalidArgument, "Play.property_hints"});
            descriptor.range.isInteger = integer != 0;
            auto &info = descriptor.presentation;
            info.isHidden = hidden != 0;
            info.elementIndex = a_reader.u32();
            info.elementCount = a_reader.u32();
            info.heading = a_reader.text(256);
            info.description = a_reader.text(256);
            info.previousId = a_reader.text(128);
            if (descriptor.kind == ScriptPropertyKind::Asset)
            {
                descriptor.assetKind = static_cast<ScriptAssetKind>(a_reader.u32());
            }
            if (descriptor.kind == ScriptPropertyKind::Enum)
            {
                const auto count = a_reader.u32();
                if (count > k_maxScriptPropertyOptions)
                {
                    return Result<std::vector<ScriptTypeDescriptor>>::failure(
                        {ErrorCategory::InvalidArgument, "Play.property_options"});
                }
                for (std::uint32_t option = 0; option < count && a_reader.valid; ++option)
                {
                    descriptor.options.push_back({a_reader.text(128), a_reader.text(256)});
                }
            }
            type.properties.push_back(std::move(descriptor));
        }
        auto validated = validate_script_type(type);
        if (!validated.has_value() || !typeIds.insert(type.typeId).second)
            return Result<std::vector<ScriptTypeDescriptor>>::failure(
                {ErrorCategory::InvalidArgument, "Play.type_metadata"});
        types.push_back(std::move(type));
    }
    if (!a_reader.complete())
    {
        return Result<std::vector<ScriptTypeDescriptor>>::failure({ErrorCategory::InvalidArgument, "Play.types"});
    }
    return Result<std::vector<ScriptTypeDescriptor>>::success(std::move(types));
}

/// @brief GPU に渡す行列の有限値と affine 形状を検証する
bool is_valid_affine(const math::float4x4 &a_matrix)
{
    return math::is_finite(a_matrix) && a_matrix.values[0][3] == 0 && a_matrix.values[1][3] == 0 &&
           a_matrix.values[2][3] == 0 && a_matrix.values[3][3] == 1;
}

/// @brief Scene と同じ RGB・強度の前提を適用し、GPU 向けの異常値を IPC 境界で止める
bool is_valid_light_color(const math::float3 &a_color, float a_intensity) noexcept
{
    return a_color.x >= 0.0f && a_color.x <= 1.0f && a_color.y >= 0.0f && a_color.y <= 1.0f &&
           a_color.z >= 0.0f && a_color.z <= 1.0f && std::isfinite(a_intensity) && a_intensity >= 0.0f;
}

/// @brief Play IPC が GPU へ渡す再生設定・数値・参照を先に検証する
bool is_valid_effect(const RenderEffectEmitter &a_emitter) noexcept
{
    const auto directionLength = math::dot(a_emitter.direction, a_emitter.direction);
    for (const auto &sample : a_emitter.particleGradient)
    {
        if (!std::ranges::all_of(sample, [](float a_v) { return a_v >= 0 && a_v <= 1; }))
        {
            return false;
        }
    }
    return is_valid_effect_particle_settings(a_emitter.particles) &&
           is_valid_effect_advanced_settings(a_emitter.advanced) && is_valid_effect_table(a_emitter) &&
           std::isfinite(a_emitter.elapsedSeconds) &&
           std::ranges::all_of(a_emitter.particleSizeCurve, [](float a_v) { return a_v >= 0 && a_v <= 100; }) &&
           math::is_finite(a_emitter.origin) && math::is_finite(a_emitter.direction) &&
           std::isfinite(directionLength) && directionLength > 1.0e-8f &&
           std::isfinite(a_emitter.ageSeconds) && a_emitter.ageSeconds >= 0.0f &&
           std::isfinite(a_emitter.lifetimeSeconds) && a_emitter.lifetimeSeconds > 0.0f &&
           a_emitter.lifetimeSeconds <= k_maxEffectLifetime &&
           std::isfinite(a_emitter.speed) && a_emitter.speed >= 0.0f && a_emitter.speed <= k_maxEffectSpeed &&
           std::isfinite(a_emitter.size) && a_emitter.size > 0.0f && a_emitter.size <= k_maxEffectSize &&
           a_emitter.count > 0 && a_emitter.count <= k_maxEffectParticleCount &&
           is_valid_effect_playback(a_emitter.playback) && is_valid_effect_blend_mode(a_emitter.blendMode) &&
           is_valid_effect_render_mode(a_emitter.renderMode) && is_valid_effect_motion(a_emitter.motion) &&
           std::ranges::all_of(a_emitter.color, [](float a_value)
           { return std::isfinite(a_value) && a_value >= 0.0f && a_value <= 1.0f; }) &&
           (!a_emitter.textureAssetId || is_valid_asset_id(*a_emitter.textureAssetId)) &&
           (!a_emitter.modelAssetId || (a_emitter.renderMode == EffectRenderMode::Mesh &&
                                         is_valid_asset_id(*a_emitter.modelAssetId))) &&
           (!a_emitter.materialAssetId || is_valid_asset_id(*a_emitter.materialAssetId));
}

/// @brief 更新値の数・Identity・数学的前提を確かめ、壊れた子の値を描画側へ公開しない
bool is_valid_view(const PlayViewSnapshot &a_snapshot)
{
    if (a_snapshot.render.lines.size() > k_maxRenderLines ||
        !std::ranges::all_of(a_snapshot.render.lines, is_valid_render_line))
    {
        return false;
    }
    if (!std::isfinite(a_snapshot.render.animationTimeSeconds) || a_snapshot.render.animationTimeSeconds < 0.0)
    {
        return false;
    }
    if (a_snapshot.render.objects.size() > k_maxMessageBytes / k_minViewObjectBytes ||
        a_snapshot.transforms.size() > k_maxMessageBytes / k_minViewTransformBytes)
    {
        return false;
    }
    const auto &renderIds = a_snapshot.render.objectIds;
    if ((!renderIds.empty() && renderIds.size() != a_snapshot.render.objects.size()) ||
        !std::ranges::all_of(renderIds, [](const std::string &a_id) { return a_id.empty() || parse_scene_object_key(a_id); }))
    {
        return false;
    }
    if (const auto &camera = a_snapshot.render.camera)
    {
        if (!is_valid_affine(camera->view) ||
            !math::perspective_rh_zo(camera->verticalFovRadians, 1.0f, camera->nearClip, camera->farClip).has_value())
            return false;
    }
    if (a_snapshot.render.decals.size() > k_maxMessageBytes / sizeof(math::float4x4) ||
        !std::ranges::all_of(a_snapshot.render.decals, [](const RenderDecalData &a_decal)
                             { return is_valid_affine(a_decal.world) && is_valid_asset_id(a_decal.materialId); }))
    {
        return false;
    }
    for (const auto &object : a_snapshot.render.objects)
    {
        if (!is_valid_affine(object.world) || !is_valid_mesh_asset_id(object.meshId) ||
            (object.modelMeshIndex && is_builtin_mesh_id(object.meshId)) ||
            (object.animation && !is_valid_animation_frame(*object.animation)) ||
            (object.materialId && !is_valid_asset_id(*object.materialId)) ||
            (object.textureOverride && (!is_valid_asset_id(object.textureOverride->assetId) ||
                                        object.textureOverride->data.isCube)) ||
            (object.baseColorOverride && !std::ranges::all_of(*object.baseColorOverride, [](float a_value)
                { return 0.0f <= a_value && a_value <= 1.0f; })))
        {
            return false;
        }
        if (object.materialSlotOverrides.size() > k_maxModelMaterialSlots)
        {
            return false;
        }
        std::string_view previous;
        for (const auto &entry : object.materialSlotOverrides)
        {
            if (!is_valid_model_material_slot_id(entry.slotId) ||
                !is_valid_asset_id(entry.materialAssetId) || entry.slotId <= previous)
            {
                return false;
            }
            previous = entry.slotId;
        }
        if (object.materialParameters.size() > k_maxModelMaterialSlots * k_maxMaterialInstructions)
        {
            return false;
        }
        for (const auto &entry : object.materialParameters)
        {
            if (!is_valid_model_material_slot_id(entry.slotId) || !is_valid_asset_id(entry.materialId) ||
                entry.name.empty() || entry.name.size() > k_maxMaterialNameBytes || entry.width < 1 ||
                entry.width > 4 ||
                !std::ranges::all_of(entry.value, [](float a_value) { return std::isfinite(a_value); }))
            {
                return false;
            }
        }
    }
    if (a_snapshot.render.gameUiShapes.size() > k_maxGameUiShapes ||
        !std::ranges::all_of(a_snapshot.render.gameUiShapes,
                             [](const GameUiShape &a_shape)
                             {
                                 return valid_game_ui_shape(a_shape) && (a_shape.kind != GameUiShapeKind::Image ||
                                                                         is_valid_uuid_text(a_shape.textureAssetId));
                             }) ||
        a_snapshot.render.gameUi.size() > k_maxGameUiWidgets ||
        !std::ranges::all_of(
            a_snapshot.render.gameUi,
            [](const GameUiWidget &a_widget)
            {
                return a_widget.kind <= GameUiKind::Image && valid_game_ui_rect(a_widget.rect) &&
                       valid_game_ui_style(a_widget) && a_widget.fraction >= 0.0f && a_widget.fraction <= 1.0f &&
                       a_widget.text.size() <= k_maxGameUiTextBytes && is_valid_utf8_text(a_widget.text) &&
                       a_widget.text.find_first_of("\r\n") == std::string::npos &&
                       (a_widget.textureAssetId.empty() ||
                        (a_widget.kind == GameUiKind::Image && is_valid_uuid_text(a_widget.textureAssetId)));
            }))
    {
        return false;
    }
    const auto &ambient = a_snapshot.render.ambientLight;
    if ((ambient && !is_valid_light_color(ambient->color, ambient->intensity)) ||
        a_snapshot.render.pointLights.size() + a_snapshot.render.spotLights.size() > k_maxRenderPointLights ||
        !std::ranges::all_of(a_snapshot.render.pointLights, is_valid_render_point_light) ||
        a_snapshot.render.directionalLights.size() > k_maxRenderDirectionalLights ||
        !std::ranges::all_of(a_snapshot.render.directionalLights, is_valid_render_directional_light) ||
        !std::ranges::all_of(a_snapshot.render.spotLights, is_valid_render_spot_light))
    {
        return false;
    }
    if (a_snapshot.render.effectEmitters.size() > k_maxViewEffectEmitters ||
        !std::ranges::all_of(a_snapshot.render.effectEmitters, is_valid_effect))
    {
        return false;
    }
    std::size_t particles = 0;
    for (const auto &emitter : a_snapshot.render.effectEmitters)
    {
        particles += emitter.count;
        if (particles > k_maxViewEffectParticles)
        {
            return false;
        }
    }
    // 要求番号は Session 内で単調増加し、同じ Scene 定義の再読込でも別の番号を使う
    std::uint64_t lastTicket = 0;
    for (const auto &scene : a_snapshot.loadedScenes)
    {
        if (scene.ticket <= lastTicket || !scene.definition)
        {
            return false;
        }
        lastTicket = scene.ticket;
    }
    std::unordered_set<std::string> ids;
    for (const auto &object : a_snapshot.transforms)
    {
        const auto key = parse_scene_object_key(object.objectId);
        if (!key || (key->ticket == 0 && !a_snapshot.hasStartupScene) ||
            (key->ticket && !std::ranges::binary_search(a_snapshot.loadedScenes, key->ticket,
                                                       {}, &PlaySceneInstance::ticket)) ||
            !ids.insert(object.objectId).second ||
            !object.transform.to_matrix().has_value())
        {
            return false;
        }
    }
    return true;
}

/// @brief 描画値と Local Transform を所有 Payload から読み、部分 Snapshot は返さない
Result<PlayViewSnapshot> read_view(Reader &a_reader, const PlayViewSnapshot *a_previous)
{
    PlayViewSnapshot snapshot;
    snapshot.tick = a_reader.u64();
    snapshot.displayRevision = a_reader.u64();
    const auto display = parse_display_settings(a_reader.text(128));
    if (!display)
    {
        return Result<PlayViewSnapshot>::failure({ErrorCategory::InvalidArgument, "Play.view.display"});
    }
    snapshot.display = *display;
    const auto hasAudioOutput = a_reader.u32();
    if (!a_reader.valid || hasAudioOutput > 1)
    {
        return Result<PlayViewSnapshot>::failure({ErrorCategory::InvalidArgument, "Play.view.audio_output"});
    }
    snapshot.hasAudioOutput = hasAudioOutput != 0;
    snapshot.render.animationTimeSeconds = std::bit_cast<double>(a_reader.u64());
    const auto hasCamera = a_reader.u32();
    if (hasCamera > 1)
    {
        a_reader.valid = false;
    }
    if (hasCamera == 1)
    {
        RenderCameraData camera;
        camera.view = a_reader.matrix();
        camera.verticalFovRadians = a_reader.real();
        camera.nearClip = a_reader.real();
        camera.farClip = a_reader.real();
        snapshot.render.camera = camera;
    }
    const auto objects = a_reader.u32();
    if (objects > (a_reader.size - a_reader.offset) / k_minViewObjectBytes)
    {
        a_reader.valid = false;
    }
    for (std::uint32_t index = 0; index < objects && a_reader.valid; ++index)
    {
        RenderObjectData object{a_reader.matrix(), a_reader.text(256)};
        const auto hasModelMeshIndex = a_reader.u32();
        if (hasModelMeshIndex > 1)
        {
            a_reader.valid = false;
        }
        if (hasModelMeshIndex == 1)
        {
            object.modelMeshIndex = a_reader.u32();
        }
        auto material = a_reader.text(36);
        if (!material.empty())
        {
            object.materialId.emplace(std::move(material));
        }
        auto texture = a_reader.text(36);
        if (!texture.empty())
        {
            if (!is_valid_asset_id(texture))
            {
                a_reader.valid = false;
                break;
            }
            snapshot.textureOverrides.push_back({index, std::move(texture)});
        }
        const auto hasBaseColorOverride = a_reader.u32();
        if (hasBaseColorOverride > 1)
        {
            a_reader.valid = false;
        }
        if (hasBaseColorOverride == 1)
        {
            object.baseColorOverride = std::array{a_reader.real(), a_reader.real(), a_reader.real(), a_reader.real()};
        }
        const auto slots = a_reader.u32();
        if (slots > k_maxModelMaterialSlots)
        {
            a_reader.valid = false;
        }
        for (std::uint32_t slot = 0; slot < slots && a_reader.valid; ++slot)
        {
            object.materialSlotOverrides.push_back({a_reader.text(36), a_reader.text(36)});
        }
        const auto parameters = a_reader.u32();
        if (parameters > k_maxModelMaterialSlots * k_maxMaterialInstructions)
        {
            a_reader.valid = false;
        }
        for (std::uint32_t i = 0; i < parameters && a_reader.valid; ++i)
        {
            object.materialParameters.push_back({a_reader.text(36),
                                                 a_reader.text(36),
                                                 a_reader.text(k_maxMaterialNameBytes),
                                                 a_reader.u32(),
                                                 {a_reader.real(), a_reader.real(), a_reader.real(), a_reader.real()}});
        }
        const auto hasAnimation = a_reader.u32();
        if (hasAnimation > 1)
        {
            a_reader.valid = false;
        }
        if (hasAnimation == 1)
        {
            const auto clip = a_reader.u32();
            const auto flags = a_reader.u32();
            const auto from = a_reader.u32();
            const auto start = a_reader.real();
            const auto speed = a_reader.real();
            const auto transition = a_reader.real();
            const auto elapsed = std::bit_cast<double>(a_reader.u64());
            const auto fromStart = std::bit_cast<double>(a_reader.u64());
            const auto fromSpeed = a_reader.real();
            constexpr auto k_clipMax = (std::numeric_limits<std::uint16_t>::max)();
            constexpr auto k_noTransition = (std::numeric_limits<std::uint32_t>::max)();
            if (clip > k_clipMax || flags > 63u || (from > k_clipMax && from != k_noTransition))
            {
                a_reader.valid = false;
            }
            const auto fromClip = from == k_noTransition ? std::nullopt : std::optional{static_cast<std::uint16_t>(from)};
            object.animation = AnimationPlaybackFrame{
                {static_cast<std::uint16_t>(clip), start, speed, (flags & 1u) != 0, (flags & 2u) != 0, fromClip, transition},
                elapsed, fromStart, fromSpeed, (flags & 4u) != 0, (flags & 8u) != 0};
            object.animation->layerOffsetSeconds = std::bit_cast<double>(a_reader.u64());
            if ((flags & k_animationStateFlag) != 0)
            {
                const auto stateIndex = a_reader.u32();
                if (stateIndex >= k_maxAnimationStates)
                {
                    a_reader.valid = false;
                }
                object.animation->controllerState = static_cast<std::uint16_t>(stateIndex);
            }
            auto &motion = object.animation->motion;
            const auto walkClip = a_reader.u32();
            const auto runClip = a_reader.u32();
            motion.runWeight = a_reader.real();
            // Blend Tree のある Object のみ拡張領域を読む。件数と重みを検査してから描画へ公開する
            const auto readBlend = [&]() -> std::shared_ptr<const AnimationBlendSamples>
            {
                if ((flags & k_animationBlendFlag) == 0 || !a_reader.valid)
                {
                    return {};
                }
                const auto count = a_reader.u32();
                if (count == 0)
                {
                    return {};
                }
                if (count > k_maxAnimationBlendPoints)
                {
                    a_reader.valid = false;
                    return {};
                }
                auto samples = std::make_shared<AnimationBlendSamples>(count);
                for (auto &sample : *samples)
                {
                    const auto sampleClipIndex = a_reader.u32();
                    if (sampleClipIndex > k_clipMax)
                    {
                        a_reader.valid = false;
                        return {};
                    }
                    sample.clip = static_cast<std::uint16_t>(sampleClipIndex);
                    sample.weight = a_reader.real();
                }
                if (!is_valid_animation_blend(samples))
                {
                    a_reader.valid = false;
                    return {};
                }
                return samples;
            };
            motion.blend = readBlend();
            motion.fromBlend = readBlend();
            const auto actionLayer = a_reader.u32();
            motion.actionSeconds = std::bit_cast<double>(a_reader.u64());
            const auto rootMotion = a_reader.u32();
            const auto feetPresent = a_reader.u32();
            if (rootMotion > k_maxAnimationMaskJoints || feetPresent > 1)
            {
                a_reader.valid = false;
            }
            if (rootMotion != 0)
            {
                motion.extractedRoot = static_cast<std::uint16_t>(rootMotion - 1);
            }
            if (feetPresent == 1)
            {
                auto feet = std::make_shared<AnimationFeet>();
                for (auto &target : *feet)
                {
                    const auto joint = a_reader.u32();
                    if (joint >= k_maxAnimationMaskJoints)
                    {
                        a_reader.valid = false;
                    }
                    target.ankle = static_cast<std::uint16_t>(joint);
                    target.weight = a_reader.real();
                    for (auto &value : target.offset)
                    {
                        value = a_reader.real();
                    }
                    for (auto &value : target.normal)
                    {
                        value = a_reader.real();
                    }
                }
                motion.feet = std::move(feet);
            }
            if (walkClip > k_clipMax || runClip > k_clipMax || actionLayer > k_maxAnimationLayers)
            {
                a_reader.valid = false;
            }
            motion.walkClip = static_cast<std::uint16_t>(walkClip);
            motion.runClip = static_cast<std::uint16_t>(runClip);
            if (actionLayer != 0)
            {
                motion.actionLayer = static_cast<std::uint16_t>(actionLayer - 1);
            }
            const auto stepCount = a_reader.u32();
            if (stepCount > k_maxAnimationPoseSteps)
            {
                a_reader.valid = false;
            }
            if (a_reader.valid && stepCount != 0)
            {
                auto steps = std::make_shared<AnimationPoseSequence>(stepCount);
                for (auto &step : *steps)
                {
                    const auto stepClip = a_reader.u32();
                    const auto looping = a_reader.u32();
                    if (stepClip > k_clipMax || looping > 1u)
                    {
                        a_reader.valid = false;
                        break;
                    }
                    step.clip = static_cast<std::uint16_t>(stepClip);
                    step.isLooping = looping != 0;
                    step.seconds = std::bit_cast<double>(a_reader.u64());
                    step.weight = a_reader.real();
                    step.blend = readBlend();
                }
                object.animation->interruptedPose = std::move(steps);
            }
            const auto layerCount = a_reader.u32();
            if (layerCount > k_maxAnimationLayers)
            {
                a_reader.valid = false;
            }
            if (a_reader.valid && layerCount != 0)
            {
                auto layers = std::make_shared<AnimationLayers>(layerCount);
                for (auto &layer : *layers)
                {
                    const auto layerClip = a_reader.u32();
                    const auto layerFlags = a_reader.u32();
                    layer.startSeconds = a_reader.real();
                    layer.speed = a_reader.real();
                    layer.weight = a_reader.real();
                    layer.fadeSeconds = a_reader.real();
                    const auto maskCount = a_reader.u32();
                    const auto priority = a_reader.u32();
                    if (layerClip > k_clipMax || layerFlags > 15u || maskCount > k_maxAnimationMaskJoints ||
                        priority > k_clipMax)
                    {
                        a_reader.valid = false;
                        break;
                    }
                    layer.clip = static_cast<std::uint16_t>(layerClip);
                    layer.isLooping = (layerFlags & 1u) != 0;
                    layer.isAdditive = (layerFlags & 2u) != 0;
                    layer.isTriggered = (layerFlags & 4u) != 0;
                    layer.canInterrupt = (layerFlags & 8u) != 0;
                    layer.priority = static_cast<std::uint16_t>(priority);
                    layer.mask.resize(maskCount);
                    for (auto &weight : layer.mask)
                    {
                        weight = a_reader.real();
                    }
                }
                object.animation->playback.layers = std::move(layers);
            }
        }
        snapshot.render.objects.push_back(std::move(object));
    }
    const auto objectIds = a_reader.u32();
    if (objectIds != 0 && objectIds != objects)
    {
        a_reader.valid = false;
    }
    for (std::uint32_t index = 0; index < objectIds && a_reader.valid; ++index)
    {
        snapshot.render.objectIds.push_back(a_reader.text(128));
    }
    const auto transforms = a_reader.u32();
    if (transforms > (a_reader.size - a_reader.offset) / k_minViewTransformBytes)
    {
        a_reader.valid = false;
    }
    for (std::uint32_t index = 0; index < transforms && a_reader.valid; ++index)
    {
        snapshot.transforms.push_back({a_reader.text(128), a_reader.transform()});
    }
    const auto readFour = [&]()
    { return std::array{a_reader.real(), a_reader.real(), a_reader.real(), a_reader.real()}; };
    const auto widgets = a_reader.u32();
    if (widgets > k_maxGameUiWidgets)
    {
        a_reader.valid = false;
    }
    for (std::uint32_t index = 0; index < widgets && a_reader.valid; ++index)
    {
        const auto kind = a_reader.u32();
        const std::array rect{a_reader.real(), a_reader.real(), a_reader.real(), a_reader.real()};
        auto label = a_reader.text(k_maxGameUiTextBytes);
        const auto fraction = a_reader.real();
        const auto hover = a_reader.u32();
        auto texture = a_reader.text(36);
        const auto styled = a_reader.u32();
        if (kind > static_cast<std::uint32_t>(GameUiKind::Image) || hover > 1 || styled > 1)
        {
            a_reader.valid = false;
        }
        snapshot.render.gameUi.push_back({static_cast<GameUiKind>(kind), rect, std::move(label), fraction, hover == 1,
                                          std::move(texture)});
        if (styled == 1)
        {
            snapshot.render.gameUi.back().style =
                GameUiStyle{readFour(),      readFour(),      readFour(),      readFour(),
                            a_reader.real(), a_reader.real(), a_reader.real(), a_reader.real()};
        }
    }
    // kind、座標 4、色 4、太さ、重なり順。受信サイズを先に確認してから逐次復元する
    const auto shapes = a_reader.u32();
    if (shapes > k_maxGameUiShapes || shapes > (a_reader.size - a_reader.offset) / (11 * sizeof(std::uint32_t)))
    {
        a_reader.valid = false;
    }
    for (std::uint32_t index = 0; index < shapes && a_reader.valid; ++index)
    {
        snapshot.render.gameUiShapes.push_back(
            {static_cast<GameUiShapeKind>(a_reader.u32()), readFour(), readFour(), a_reader.real(), a_reader.u32()});
        auto &shape = snapshot.render.gameUiShapes.back();
        if (shape.kind == GameUiShapeKind::Polygon)
        {
            const auto count = a_reader.u32();
            if (!a_reader.valid || count < 3 || count > k_maxGameUiPolygonPoints ||
                count > (a_reader.size - a_reader.offset) / (2 * sizeof(float)))
            {
                a_reader.valid = false;
                break;
            }
            shape.points.reserve(count);
            for (std::uint32_t point = 0; point < count; ++point)
            {
                shape.points.push_back({a_reader.real(), a_reader.real()});
            }
        }
        else if (shape.kind == GameUiShapeKind::Image)
        {
            shape.textureAssetId = a_reader.text(36);
            shape.rotationDegrees = a_reader.real();
            shape.pivot = {a_reader.real(), a_reader.real()};
            shape.slices = readFour();
        }
    }
    const auto hasAmbientLight = a_reader.u32();
    if (hasAmbientLight > 1)
    {
        a_reader.valid = false;
    }
    if (hasAmbientLight == 1)
    {
        snapshot.render.ambientLight = RenderAmbientLight{a_reader.vector3(), a_reader.real()};
    }
    const auto pointLights = a_reader.u32();
    if (pointLights > k_maxRenderPointLights || pointLights > (a_reader.size - a_reader.offset) / k_viewPointLightBytes)
    {
        a_reader.valid = false;
    }
    if (a_reader.valid)
    {
        // 大きい Snapshot も Wire に収まる件数を確認してから一度だけ確保する
        snapshot.render.pointLights.reserve(pointLights);
    }
    for (std::uint32_t index = 0; index < pointLights && a_reader.valid; ++index)
    {
        snapshot.render.pointLights.push_back(
            {a_reader.vector3(), a_reader.real(), a_reader.vector3(), a_reader.real(), a_reader.u32()});
    }
    const auto directionalLights = a_reader.u32();
    if (directionalLights > k_maxRenderDirectionalLights)
    {
        a_reader.valid = false;
    }
    for (std::uint32_t index = 0; index < directionalLights && a_reader.valid; ++index)
    {
        snapshot.render.directionalLights.push_back(
            {a_reader.vector3(), a_reader.real(), a_reader.vector3(), a_reader.u32()});
    }
    const auto spotLights = a_reader.u32();
    // クラスタ一覧の上限と、実際に到着した Payload の件数をどちらも Allocation 前に確認する
    if (spotLights > k_maxRenderSpotLights || snapshot.render.pointLights.size() + spotLights > k_maxRenderPointLights ||
        spotLights > (a_reader.size - a_reader.offset) / k_viewSpotLightBytes)
    {
        a_reader.valid = false;
    }
    if (a_reader.valid)
    {
        snapshot.render.spotLights.reserve(spotLights);
    }
    for (std::uint32_t index = 0; index < spotLights && a_reader.valid; ++index)
    {
        snapshot.render.spotLights.push_back({a_reader.vector3(), a_reader.real(), a_reader.vector3(), a_reader.real(),
                                              a_reader.vector3(), a_reader.real(), a_reader.real(), a_reader.u32()});
    }
    const auto decals = a_reader.u32();
    if (decals > (a_reader.size - a_reader.offset) / (sizeof(math::float4x4) + sizeof(std::uint32_t)))
    {
        a_reader.valid = false;
    }
    for (std::uint32_t index = 0; index < decals && a_reader.valid; ++index)
    {
        snapshot.render.decals.push_back({a_reader.matrix(), a_reader.text(256)});
    }
    const auto effects = a_reader.u32();
    if (effects > k_maxViewEffectEmitters || effects > (a_reader.size - a_reader.offset) / k_viewEffectBytes)
    {
        a_reader.valid = false;
    }
    if (a_reader.valid)
    {
        snapshot.render.effectEmitters.reserve(effects);
    }
    for (std::uint32_t index = 0; index < effects && a_reader.valid; ++index)
    {
        RenderEffectEmitter emitter;
        emitter.origin = a_reader.vector3();
        emitter.direction = a_reader.vector3();
        emitter.ageSeconds = a_reader.real();
        emitter.lifetimeSeconds = a_reader.real();
        emitter.speed = a_reader.real();
        emitter.size = a_reader.real();
        for (auto &channel : emitter.color)
        {
            channel = a_reader.real();
        }
        emitter.count = a_reader.u32();
        emitter.seed = a_reader.u32();
        emitter.playback.startDelay = a_reader.real();
        emitter.playback.emissionDuration = a_reader.real();
        emitter.playback.emissionRate = a_reader.u32();
        const auto isLooping = a_reader.u32();
        a_reader.valid = a_reader.valid && isLooping <= 1;
        emitter.playback.isLooping = isLooping != 0;
        emitter.blendMode = static_cast<EffectBlendMode>(a_reader.u32());
        emitter.renderMode = static_cast<EffectRenderMode>(a_reader.u32());
        emitter.motion = {a_reader.real(), a_reader.real(), a_reader.real()};
        // 構造体のパディングに依存せず、確定した描画値だけを受け取る
        auto &particle = emitter.particles;
        particle.gravity = a_reader.real();
        particle.spread = a_reader.real();
        particle.endSize = a_reader.real();
        particle.endOpacity = a_reader.real();
        particle.emissive = a_reader.real();
        particle.beamLength = a_reader.real();
        particle.ringRadius = a_reader.real();
        particle.spin = a_reader.real();
        particle.softness = a_reader.real();
        particle.jitter = a_reader.real();
        const auto collision = a_reader.u32();
        a_reader.valid = a_reader.valid && collision <= 1;
        particle.collidesWithFloor = collision != 0;
        for (auto &value : particle.endTint)
        {
            value = a_reader.real();
        }
        for (auto &sample : emitter.particleGradient)
        {
            for (auto &value : sample)
            {
                value = a_reader.real();
            }
        }
        for (auto &value : emitter.particleSizeCurve)
        {
            value = a_reader.real();
        }
        emitter.instanceKey = a_reader.u64();
        emitter.elapsedSeconds = std::bit_cast<double>(a_reader.u64());
        emitter.eventSourceKey = a_reader.u64();
        const auto history = a_reader.u32();
        a_reader.valid = a_reader.valid && history <= 1;
        emitter.preserveHistory = history != 0;
        auto &advanced = emitter.advanced;
        const auto worldSpace = a_reader.u32();
        a_reader.valid = a_reader.valid && worldSpace <= 1;
        advanced.worldSpace = worldSpace != 0;
        advanced.columns = a_reader.u32();
        advanced.rows = a_reader.u32();
        advanced.fps = a_reader.real();
        const auto loopAtlas = a_reader.u32();
        a_reader.valid = a_reader.valid && loopAtlas <= 1;
        advanced.loopAtlas = loopAtlas != 0;
        const auto depthCollision = a_reader.u32();
        a_reader.valid = a_reader.valid && depthCollision <= 1;
        advanced.depthCollision = depthCollision != 0;
        advanced.restitution = a_reader.real();
        advanced.eventSource = a_reader.u32();
        advanced.trigger = static_cast<EffectTrigger>(a_reader.u32());
        advanced.childCount = a_reader.u32();
        advanced.trailSeconds = a_reader.real();
        advanced.segments = a_reader.u32();
        advanced.beamNoise = a_reader.real();
        advanced.beamFrequency = a_reader.real();
        advanced.endWidth = a_reader.real();
        advanced.softDistance = a_reader.real();
        advanced.distortion = a_reader.real();
        advanced.lighting = a_reader.real();
        advanced.lodStart = a_reader.real();
        advanced.lodEnd = a_reader.real();
        advanced.maxDistance = a_reader.real();
        advanced.boundsRadius = a_reader.real();
        advanced.priority = a_reader.u32();
        // 可変長のテーブルは確保前にサイズとパケット残量を検証する
        const auto rows = a_reader.u32();
        if ((rows != 0 && rows != k_effectLutSize) || !a_reader.valid ||
            rows > (a_reader.size - a_reader.offset) / (5 * sizeof(float)))
        {
            a_reader.valid = false;
            break;
        }
        emitter.lifetimeTable.resize(rows);
        for (auto &row : emitter.lifetimeTable)
        {
            for (auto &value : row)
            {
                value = a_reader.real();
            }
        }
        for (auto *reference : {&emitter.textureAssetId, &emitter.modelAssetId, &emitter.materialAssetId})
        {
            auto id = a_reader.text(36);
            if (!id.empty())
            {
                *reference = std::move(id);
            }
        }
        snapshot.render.effectEmitters.push_back(std::move(emitter));
    }
    const auto lineCount = a_reader.u32();
    if (lineCount > k_maxRenderLines || lineCount > (a_reader.size - a_reader.offset) / (10 * sizeof(float)))
    {
        a_reader.valid = false;
    }
    for (std::uint32_t index = 0; index < lineCount && a_reader.valid; ++index)
    {
        snapshot.render.lines.push_back({a_reader.vector3(), a_reader.vector3(),
            {a_reader.real(), a_reader.real(), a_reader.real(), a_reader.real()}});
    }
    const auto hasStartup = a_reader.u32();
    const auto sceneCount = a_reader.u32();
    if (!a_reader.valid || hasStartup > 1 || sceneCount > (a_reader.size - a_reader.offset) / 12)
    {
        return Result<PlayViewSnapshot>::failure({ErrorCategory::InvalidArgument, "Play.view.scene_count"});
    }
    snapshot.hasStartupScene = hasStartup != 0;
    for (std::uint32_t index = 0; index < sceneCount && a_reader.valid; ++index)
    {
        const auto ticket = a_reader.u64();
        const auto text = a_reader.text(Scene::k_maxFileBytes);
        std::shared_ptr<const Scene> scene;
        if (a_previous)
        {
            const auto &previous = a_previous->loadedScenes;
            const auto found = std::ranges::lower_bound(previous, ticket, {}, &PlaySceneInstance::ticket);
            if (found != previous.end() && found->ticket == ticket)
            {
                scene = found->definition;
            }
        }
        // 再送では同じ定義を使い、未知の番号を空本文で登録したり既存の番号を上書きしたりしない
        if (!a_reader.valid || text.empty() != static_cast<bool>(scene))
        {
            return Result<PlayViewSnapshot>::failure({ErrorCategory::InvalidArgument, "Play.view.scene_reference"});
        }
        if (!scene)
        {
            auto parsed = Scene::parse(text);
            if (!parsed.has_value())
            {
                return Result<PlayViewSnapshot>::failure(*parsed.try_error());
            }
            scene = std::make_shared<const Scene>(parsed.take_value());
        }
        snapshot.loadedScenes.push_back({ticket, std::move(scene)});
    }
    if (!a_reader.complete() || !is_valid_view(snapshot))
    {
        return Result<PlayViewSnapshot>::failure({ErrorCategory::InvalidArgument, "Play.view_payload"});
    }
    return Result<PlayViewSnapshot>::success(std::move(snapshot));
}
} // namespace

struct PlayClient::State final
{
    PlayClientConfig config;
    PlayStopTrace stopTrace;
    std::uint64_t stopWriteEnd = 0;
    std::thread::id owner = std::this_thread::get_id();
    PlayState state = PlayState::Idle;
    Endpoint endpoint;
    GameInputState pendingInput;
    Handle job;
    Handle process;
    std::uint64_t deadline = 0;
    std::uint64_t nextRequest = 1;
    std::uint64_t reloadRequest = 0;
    std::string reloadError;
    std::vector<ScriptTypeDescriptor> types;
    std::vector<PlayPropertyAck> acks;
    std::unordered_map<std::uint64_t, PlayPropertyAck> pending;
    std::vector<PlayTransformAck> transformAcks;
    std::vector<std::string> logHistory;
    std::uint64_t droppedLogs = 0;
    std::unordered_map<std::uint64_t, PlayTransformAck> pendingTransforms;
    std::optional<PlayViewSnapshot> view;
    // 最後に送信予約に成功した状態を保持し、同じフレーム内容の再送を抑える
    HardwareSnapshot lastHardware;
    std::uint64_t viewRequest = 0;
    std::uint64_t viewDeadline = 0;
    std::uint64_t viewWriteEnd = 0;
    std::string error;
    bool isDescribe = false;
    bool hasMetadata = false;
    bool hasReady = false;
    bool wasStopRequested = false;
    bool isDebug = false;
    bool hasDebugWaiting = false;
    bool hasDebugContinued = false;
    bool acceptsInput = false;
    bool isInputCaptured = false;
    std::optional<math::float2> inputPointer;
    std::array<GamepadFrame, k_gamepadCount> inputGamepads{};
    bool hasPendingInput = false;

    /// @brief 前回の保持状態と比較する。押下と解放は同じ Frame 内で完結した場合も毎回送る
    [[nodiscard]] bool has_gamepad_changes(const GameInputFrame &a_input) const noexcept
    {
        for (std::size_t slot = 0; slot < inputGamepads.size(); ++slot)
        {
            const auto &previous = inputGamepads[slot];
            const auto &current = a_input.gamepads[slot];
            if (current.isConnected != previous.isConnected || current.axes != previous.axes)
            {
                return true;
            }
            for (std::size_t button = 0; button < current.buttons.size(); ++button)
            {
                if (current.buttons[button] != (previous.buttons[button] & k_inputDown))
                {
                    return true;
                }
            }
        }
        return false;
    }

    /// @brief 描画を初期化しない型取得・埋め込み Play は従来の起動期限を使う
    [[nodiscard]] std::uint64_t startup_deadline() const noexcept
    {
        return GetTickCount64() + (isDescribe || config.isHeadless ? k_startTimeoutMs : k_windowStartTimeoutMs);
    }

    /// @brief Pipe 停滞中は新規 Frame を積み増さず、入力の境界を一つにまとめる
    Result<void> queue_input()
    {
        if (!hasPendingInput || endpoint.outgoing.size() != endpoint.sent)
        {
            return Result<void>::success();
        }
        Writer payload;
        payload.input(pendingInput.take_frame());
        hasPendingInput = false;
        return endpoint.queue(Message::Input, 0, payload);
    }

    /// @brief 所有子 Process だけを終了して通信を閉じ、失敗を保存する
    void fail(std::string a_error)
    {
        error = std::move(a_error);
        state = PlayState::Failed;
        view.reset();
        viewRequest = 0;
        pendingTransforms.clear();
        transformAcks.clear();
        job.reset();
        endpoint.pipe.reset();
        process.reset();
        stopTrace.released = GetTickCount64();
    }
};

PlayClient::PlayClient(ConstructionKey, PlayClientConfig a_config) : m_state(std::make_unique<State>())
{
    m_state->config = std::move(a_config);
}

Result<std::unique_ptr<PlayClient>> PlayClient::create(PlayClientConfig a_config)
{
    if (!a_config.executable.is_absolute() || !a_config.module.is_absolute() ||
        (a_config.contentRoot && !a_config.contentRoot->is_absolute()))
        return Result<std::unique_ptr<PlayClient>>::failure({ErrorCategory::InvalidArgument, "Play.absolute_paths"});
    if (!a_config.projectId.empty() && !is_valid_uuid_text(a_config.projectId))
    {
        return Result<std::unique_ptr<PlayClient>>::failure({ErrorCategory::InvalidArgument, "Play.project_id"});
    }
    if (a_config.isEmbedded && !a_config.isHeadless)
    {
        return Result<std::unique_ptr<PlayClient>>::failure({ErrorCategory::InvalidArgument, "Play.embedded_headless"});
    }
    if (a_config.moduleConfiguration && !is_valid_script_configuration(*a_config.moduleConfiguration))
        return Result<std::unique_ptr<PlayClient>>::failure(
            {ErrorCategory::InvalidArgument, "Play.module_configuration"});
    try
    {
        return Result<std::unique_ptr<PlayClient>>::success(
            std::make_unique<PlayClient>(ConstructionKey{}, std::move(a_config)));
    }
    catch (...)
    {
        return Result<std::unique_ptr<PlayClient>>::failure({ErrorCategory::PlatformFailure, "Play.create"});
    }
}

PlayClient::~PlayClient()
{
    // 明示 Close は Stop Callback の機会を与える。停止しない子は期限後 Job で回収する
    if (m_state && m_state->process.value && std::this_thread::get_id() == m_state->owner)
    {
        const auto requested = stop();
        (void)requested;
        const auto deadline = GetTickCount64() + k_stopTimeoutMs;
        while (m_state->process.value && GetTickCount64() < deadline)
        {
            const auto progressed = poll();
            (void)progressed;
            if (m_state->process.value)
            {
                Sleep(1);
            }
        }
    }
}

Result<void> PlayClient::launch(bool a_describe, bool a_isDebug)
{
    auto &state = *m_state;
    if (std::this_thread::get_id() != state.owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "Play.launch"});
    }
    if (state.state == PlayState::Starting || state.state == PlayState::Running ||
        state.state == PlayState::Describing || state.state == PlayState::Stopping ||
        state.state == PlayState::WaitingForDebugger)
        return Result<void>::failure({ErrorCategory::InvalidState, "Play.busy"});
    state.job.reset();
    state.process.reset();
    state.endpoint = {};
    state.endpoint.isParent = true;
    state.endpoint.session = g_nextSession.fetch_add(1);
    state.nextRequest = 1;
    state.reloadRequest = 0;
    state.reloadError.clear();
    state.acks.clear();
    state.pending.clear();
    state.transformAcks.clear();
    state.logHistory.clear();
    state.droppedLogs = 0;
    state.pendingTransforms.clear();
    state.view.reset();
    state.viewRequest = 0;
    state.viewDeadline = 0;
    state.viewWriteEnd = 0;
    state.error.clear();
    state.isDescribe = a_describe;
    state.hasMetadata = false;
    state.hasReady = false;
    state.wasStopRequested = false;
    state.stopTrace = {};
    state.stopWriteEnd = 0;
    state.isDebug = a_isDebug;
    state.hasDebugWaiting = false;
    state.hasDebugContinued = false;
    state.pendingInput = {};
    state.acceptsInput = false;
    state.isInputCaptured = false;
    state.inputPointer.reset();
    state.inputGamepads = {};
    state.hasPendingInput = false;
    auto pipeName = L"\\\\.\\pipe\\CueEngine.Play." + std::to_wstring(GetCurrentProcessId()) + L"." +
                    std::to_wstring(state.endpoint.session);
    // 従来の親へ新しい Ready Payload を送らず、従来の子が受理する起動引数だけを使う
    if (state.config.isEmbedded && !a_describe)
    {
        pipeName += k_inputPipeSuffixWide;
    }
    state.endpoint.pipe = Handle(CreateNamedPipeW(
        pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr));
    if (state.endpoint.pipe.value == INVALID_HANDLE_VALUE)
    {
        return Result<void>::failure(transport_error("Play.create_pipe"));
    }
    // 非待機 Connect を先に発行し、子からの接続を受け付ける
    (void)ConnectNamedPipe(state.endpoint.pipe.value, nullptr);
    state.job = Handle(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!state.job.value ||
        !SetInformationJobObject(state.job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return Result<void>::failure(transport_error("Play.create_job"));
    auto executable = utf8_to_utf16(state.config.executable.utf8());
    auto module = utf8_to_utf16(state.config.module.utf8());
    auto directory = utf8_to_utf16(state.config.executable.parent().utf8());
    if (!executable.has_value() || !module.has_value() || !directory.has_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Play.path_encoding"});
    }
    auto command = quote(*executable.try_value()) + L" --pipe " + quote(pipeName) + L" --session " +
                   std::to_wstring(state.endpoint.session) + L" --module " + quote(*module.try_value());
    if (a_describe)
    {
        command += L" --describe";
    }
    if (a_isDebug)
    {
        command += L" --debug-wait";
    }
    if (state.config.isHeadless)
    {
        command += L" --headless";
    }
    if (state.config.isEmbedded)
    {
        command += L" --embedded";
    }
    // 識別子だけを渡し、保存先は子の Host が決める
    if (!state.config.projectId.empty() && !a_describe)
    {
        const auto &id = state.config.projectId;
        command += L" --project-id " + std::wstring(id.begin(), id.end());
    }
    // Embedded Play の子も Scene / Prefab / Asset を自身で読み込む
    if (state.config.contentRoot && !a_describe)
    {
        auto root = utf8_to_utf16(state.config.contentRoot->utf8());
        if (!root.has_value())
        {
            return Result<void>::failure(*root.try_error());
        }
        command += L" --content-root " + quote(*root.try_value());
    }
    if (state.config.moduleConfiguration)
    {
        // 制限された列挙値だけを CLI へ変換し、外部文字列を Command Line へ挿入しない
        switch (*state.config.moduleConfiguration)
        {
        case ScriptConfiguration::Debug:
            command += L" --module-configuration debug";
            break;
        case ScriptConfiguration::Development:
            command += L" --module-configuration development";
            break;
        case ScriptConfiguration::Release:
            command += L" --module-configuration release";
            break;
        }
    }
    if (state.config.maxTicks)
    {
        command += L" --max-ticks " + std::to_wstring(state.config.maxTicks);
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.try_value()->c_str(), command.data(), nullptr, nullptr, FALSE,
                        CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, directory.try_value()->c_str(), &startup,
                        &process))
        return Result<void>::failure(transport_error("Play.create_process"));
    state.process = Handle(process.hProcess);
    state.endpoint.expectedPeerProcess = process.dwProcessId;
    Handle thread(process.hThread);
    if (!AssignProcessToJobObject(state.job.value, state.process.value))
    {
        const auto error = transport_error("Play.assign_job");
        TerminateProcess(state.process.value, 1);
        state.process.reset();
        return Result<void>::failure(error);
    }
    if (ResumeThread(thread.value) == static_cast<DWORD>(-1))
    {
        return Result<void>::failure(transport_error("Play.resume"));
    }
    state.state = a_describe ? PlayState::Describing : PlayState::Starting;
    state.deadline = state.startup_deadline();
    return Result<void>::success();
}

Result<void> PlayClient::describe()
{
    try
    {
        auto launched = launch(true);
        if (!launched.has_value() && launched.try_error()->category != ErrorCategory::WrongThread &&
            launched.try_error()->operation != "Play.busy")
            m_state->fail(launched.try_error()->operation);
        return launched;
    }
    catch (...)
    {
        m_state->fail("Play.describe.exception");
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Play.describe.exception"});
    }
}

/// @brief 初回の Script 呼び出しから機器の有効状態を参照できるようにする
Result<void> PlayClient::start(const Scene &a_scene, DisplaySettings a_display, HardwareSnapshot a_hardware)
{
    return start_session(a_scene, false, a_display, a_hardware);
}

/// @brief デバッガーの接続待ちでも通常 Play と同じ初期状態を渡す
Result<void> PlayClient::start_debug(const Scene &a_scene, DisplaySettings a_display, HardwareSnapshot a_hardware)
{
    return start_session(a_scene, true, a_display, a_hardware);
}

/// @brief 不正な初期状態のまま子 Process を起動しない
Result<void> PlayClient::start_session(const Scene &a_scene, bool a_isDebug, DisplaySettings a_display,
                                       const HardwareSnapshot &a_hardware)
{
    if (std::this_thread::get_id() != m_state->owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "Play.start"});
    }
    try
    {
        auto text = a_scene.serialize();
        if (!text.has_value())
        {
            return Result<void>::failure(*text.try_error());
        }
        Writer payload;
        payload.text(*text.try_value());
        payload.text(serialize_display_settings(a_display));
        if (!a_display.is_valid() || !payload.hardware(a_hardware))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Play.start.settings"});
        }
        auto launched = launch(false, a_isDebug);
        if (!launched.has_value())
        {
            if (launched.try_error()->category != ErrorCategory::WrongThread &&
                launched.try_error()->operation != "Play.busy")
            {
                m_state->fail(launched.try_error()->operation);
            }
            return launched;
        }
        auto queued = m_state->endpoint.queue(Message::Start, 0, payload);
        if (!queued.has_value())
        {
            m_state->fail(queued.try_error()->operation);
        }
        else
        {
            m_state->lastHardware = a_hardware;
        }
        return queued;
    }
    catch (...)
    {
        m_state->fail("Play.start.exception");
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Play.start.exception"});
    }
}

Result<void> PlayClient::continue_debug()
{
    auto &state = *m_state;
    if (std::this_thread::get_id() != state.owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "Play.continue_debug"});
    }
    if (state.state != PlayState::WaitingForDebugger || !state.isDebug || !state.hasDebugWaiting ||
        state.hasDebugContinued)
        return Result<void>::failure({ErrorCategory::InvalidState, "Play.debug_not_waiting"});
    if (!is_debugger_attached())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Play.debugger_not_attached"});
    }
    try
    {
        auto queued = state.endpoint.queue(Message::ContinueDebug, 0, {});
        if (!queued.has_value())
        {
            return queued;
        }
        state.hasDebugContinued = true;
        state.state = PlayState::Starting;
        state.deadline = state.startup_deadline();
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Play.continue_debug.exception"});
    }
}

Result<void> PlayClient::poll()
{
    auto &state = *m_state;
    if (std::this_thread::get_id() != state.owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "Play.poll"});
    }
    if (!state.process.value)
    {
        return Result<void>::success();
    }
    try
    {
        auto packets = state.endpoint.pump();
        // Pipe EOF と Process 終了は競合するため、終了 Code を先に確認して診断を分類する
        DWORD exitCode = STILL_ACTIVE;
        const bool hasExited = WaitForSingleObject(state.process.value, 0) == WAIT_OBJECT_0;
        if (hasExited)
        {
            GetExitCodeProcess(state.process.value, &exitCode);
        }
        const auto observed = GetTickCount64();
        auto &trace = state.stopTrace;
        if (!trace.sent && state.stopWriteEnd && state.endpoint.bytesWritten >= state.stopWriteEnd)
        {
            trace.sent = observed;
            // 開始 Scene の分割送信中に取り消した場合も、送信完了から子の終了を待つ
            state.deadline = observed + k_stopTimeoutMs;
        }
        if (state.endpoint.isClosed && !trace.pipeClosed)
        {
            trace.pipeClosed = observed;
        }
        if (hasExited && !trace.exited)
        {
            trace.exited = observed;
            // 最後の応答が pump の直後に到着することがある。終了確認後は一度だけ排出期限を設定する
            state.state = PlayState::Stopping;
            state.deadline = observed + k_stopTimeoutMs;
        }
        // 接続を外して継続した場合も、Breakpoint 中の経過時間を通常の起動期限へ持ち越さない
        if (state.state == PlayState::Starting && state.isDebug && is_debugger_attached())
        {
            state.deadline = state.startup_deadline();
        }
        if (!packets.has_value())
        {
            // 子が Pipe を閉じてから Process が終了するまでの短い区間も停止期限で回収する
            if (packets.try_error()->nativeCode == ERROR_BROKEN_PIPE ||
                packets.try_error()->nativeCode == ERROR_PIPE_NOT_CONNECTED)
            {
                if (!hasExited && state.state != PlayState::Stopping)
                {
                    state.state = PlayState::Stopping;
                    state.deadline = GetTickCount64() + k_stopTimeoutMs;
                }
            }
            else
            {
                state.fail(packets.try_error()->operation);
                return Result<void>::success();
            }
        }
        if (packets.has_value())
        {
            for (const auto &packet : *packets.try_value())
            {
                Reader reader{packet.payload.data(), packet.payload.size()};
                if (packet.kind == Message::DebugWaiting && packet.request == 0 && reader.complete() && state.isDebug &&
                    !state.isDescribe && !state.hasDebugWaiting && !state.hasMetadata)
                {
                    state.hasDebugWaiting = true;
                    if (state.state != PlayState::Stopping)
                    {
                        state.state = PlayState::WaitingForDebugger;
                        state.deadline = GetTickCount64() + k_debugWaitTimeoutMs;
                    }
                }
                else if (packet.kind == Message::Types && (!state.isDebug || state.hasDebugContinued) &&
                         ((!state.hasMetadata && !packet.request) ||
                          (state.reloadRequest && packet.request == state.reloadRequest)))
                {
                    auto types = read_types(reader);
                    if (!types.has_value())
                    {
                        state.fail("Play.metadata_protocol");
                        return Result<void>::success();
                    }
                    state.types = types.take_value();
                    state.hasMetadata = true;
                    state.reloadRequest = 0;
                }
                else if (packet.kind == Message::ReloadRejected && state.reloadRequest &&
                         packet.request == state.reloadRequest)
                {
                    auto error = reader.text();
                    if (error.empty() || !reader.complete())
                    {
                        state.fail("Play.reload_protocol");
                        return Result<void>::success();
                    }
                    state.reloadError = std::move(error);
                    state.reloadRequest = 0;
                }
                else if (packet.kind == Message::Ready && packet.request == 0 && !state.isDescribe &&
                         state.hasMetadata && !state.hasReady)
                {
                    if (state.config.isEmbedded && !reader.complete())
                    {
                        state.acceptsInput = reader.u32() == k_inputSchema;
                    }
                    if (!reader.complete())
                    {
                        state.fail("Play.ready_protocol");
                        return Result<void>::success();
                    }
                    state.hasReady = true;
                    if (state.state != PlayState::Stopping)
                    {
                        state.state = PlayState::Running;
                    }
                }
                else if (packet.kind == Message::Ack && packet.request != 0 && !state.isDescribe)
                {
                    PlayPropertyAck ack;
                    ack.requestId = packet.request;
                    const auto accepted = reader.u32();
                    ack.isAccepted = accepted == 1;
                    ack.objectId = reader.text(128);
                    ack.scriptInstanceId = reader.text(128);
                    ack.value = reader.property();
                    ack.error = reader.text();
                    const auto expected = state.pending.find(packet.request);
                    if (!reader.complete() || accepted > 1 || state.acks.size() >= 4096 ||
                        expected == state.pending.end() || expected->second.objectId != ack.objectId ||
                        expected->second.scriptInstanceId != ack.scriptInstanceId ||
                        expected->second.value.propertyId != ack.value.propertyId ||
                        expected->second.value.kind != ack.value.kind)
                    {
                        state.fail("Play.ack_protocol");
                        return Result<void>::success();
                    }
                    state.pending.erase(expected);
                    state.acks.push_back(std::move(ack));
                }
                else if (packet.kind == Message::View && state.config.isEmbedded && state.hasReady &&
                         !state.isDescribe && packet.request != 0 && packet.request == state.viewRequest)
                {
                    auto snapshot = read_view(reader, state.view ? &*state.view : nullptr);
                    if (!snapshot.has_value() || (state.view && snapshot.try_value()->tick < state.view->tick))
                    {
                        state.fail("Play.view_protocol");
                        return Result<void>::success();
                    }
                    state.viewRequest = 0;
                    // Stop 中に遅着した確定値は検証だけ行い、古い実行画面を再公開しない
                    if (state.state == PlayState::Running)
                    {
                        state.view = snapshot.take_value();
                    }
                }
                else if (packet.kind == Message::TransformAck && packet.request != 0 && !state.isDescribe)
                {
                    PlayTransformAck ack;
                    ack.requestId = packet.request;
                    const auto accepted = reader.u32();
                    ack.isAccepted = accepted == 1;
                    ack.objectId = reader.text(128);
                    ack.transform = reader.transform();
                    ack.error = reader.text();
                    const auto expected = state.pendingTransforms.find(packet.request);
                    if (!reader.complete() || accepted > 1 || state.transformAcks.size() >= 4096 ||
                        expected == state.pendingTransforms.end() || expected->second.objectId != ack.objectId)
                    {
                        state.fail("Play.transform_ack_protocol");
                        return Result<void>::success();
                    }
                    state.pendingTransforms.erase(expected);
                    state.transformAcks.push_back(std::move(ack));
                }
                else if (packet.kind == Message::ScriptLog && packet.request == 0 && !state.isDescribe &&
                         state.hasMetadata)
                {
                    // 全件の検証後に一括で公開し、不正な途中データを履歴に混ぜない
                    const auto dropped = reader.u64();
                    const auto count = reader.u32();
                    if (count > k_logBatchLimit || (!count && !dropped) ||
                        state.droppedLogs > (std::numeric_limits<std::uint64_t>::max)() - count ||
                        dropped > (std::numeric_limits<std::uint64_t>::max)() - state.droppedLogs - count)
                    {
                        state.fail("Play.log_protocol");
                        return Result<void>::success();
                    }
                    std::vector<std::string> received;
                    received.reserve(count);
                    for (std::uint32_t i = 0; i < count; ++i)
                    {
                        const auto level = reader.u32();
                        const auto type = reader.text();
                        const auto instance = reader.text(128);
                        const auto message = reader.text();
                        if (level >= k_logLevels.size() || type.empty() != instance.empty() ||
                            (!instance.empty() && !is_valid_uuid_text(instance)))
                        {
                            state.fail("Play.log_protocol");
                            return Result<void>::success();
                        }
                        const auto source = type.empty() ? "GameSession" : type + " / " + instance;
                        received.push_back("[" + std::string(k_logLevels[level]) + "] [" + source + "] " + message);
                    }
                    if (!reader.complete())
                    {
                        state.fail("Play.log_protocol");
                        return Result<void>::success();
                    }
                    state.droppedLogs += dropped;
                    const auto total = state.logHistory.size() + count;
                    if (total > k_logHistoryLimit)
                    {
                        const auto removed = total - k_logHistoryLimit;
                        state.logHistory.erase(state.logHistory.begin(),
                                               state.logHistory.begin() + static_cast<std::ptrdiff_t>(removed));
                        state.droppedLogs += removed;
                    }
                    for (auto &entry : received)
                    {
                        state.logHistory.push_back(std::move(entry));
                    }
                }
                else if (packet.kind == Message::Error && packet.request == 0)
                {
                    auto error = reader.text();
                    state.fail(reader.complete() ? std::move(error) : "Play.error_protocol");
                    return Result<void>::success();
                }
                else
                {
                    state.fail("Play.message_protocol");
                    return Result<void>::success();
                }
            }
        }
        // 子が通信だけ閉じて停止しない場合も、有界な回収へ進める
        if (state.endpoint.isClosed && !hasExited && state.state != PlayState::Stopping)
        {
            state.state = PlayState::Stopping;
            state.deadline = GetTickCount64() + k_stopTimeoutMs;
        }
        if (hasExited && (!state.endpoint.isConnected || (state.endpoint.isClosed && state.endpoint.incoming.empty())))
        {
            if (exitCode != 0 ||
                (!state.wasStopRequested && (!state.hasMetadata || (!state.isDescribe && !state.hasReady))))
                state.fail("Play process exited: " + std::to_string(exitCode));
            else
            {
                state.state = PlayState::Stopped;
                state.view.reset();
                state.viewRequest = 0;
                state.process.reset();
                state.endpoint.pipe.reset();
                state.job.reset();
                trace.released = GetTickCount64();
            }
        }
        else if ((state.state == PlayState::Starting || state.state == PlayState::Describing ||
                  state.state == PlayState::WaitingForDebugger || state.state == PlayState::Stopping) &&
                 GetTickCount64() >= state.deadline &&
                 // Script の初期化中に停止していても、接続中だけ通常の起動期限を抑止する
                 !(state.state != PlayState::Stopping && state.isDebug && is_debugger_attached()))
            state.fail(state.state == PlayState::Stopping             ? "Play.stop_timeout"
                       : state.state == PlayState::WaitingForDebugger ? "Play.debugger_timeout"
                                                                      : "Play.start_timeout");
        // 取得要求は常に一件だけ保つ。Editor 停止中に子から Frame を蓄積させない
        if (state.state == PlayState::Running && state.config.isEmbedded)
        {
            auto input = state.queue_input();
            if (!input.has_value())
            {
                state.fail(input.try_error()->operation);
                return Result<void>::success();
            }
            // WARP などで Editor の描画が長引くと、予約した要求は次の poll まで未送信のままになる。
            // 送信待ちにも期限を設け、要求の最後のバイトを書いた時点で応答待ちへ一度だけ切り替える。
            if (state.viewRequest && state.viewWriteEnd && state.endpoint.bytesWritten >= state.viewWriteEnd)
            {
                state.viewWriteEnd = 0;
                state.viewDeadline = GetTickCount64() + k_startTimeoutMs;
            }
            else if (state.viewRequest && (state.endpoint.partialViewProgress == state.viewRequest ||
                                           (state.isDebug && is_debugger_attached())))
            {
                state.viewDeadline = GetTickCount64() + k_startTimeoutMs;
            }
            if (state.viewRequest && GetTickCount64() >= state.viewDeadline)
            {
                state.fail("Play.view_timeout");
            }
            else if (!state.viewRequest)
            {
                if (!state.nextRequest)
                {
                    state.fail("Play.request_overflow");
                }
                else
                {
                    auto queued = state.endpoint.queue(Message::RequestView, state.nextRequest, {});
                    if (!queued.has_value())
                    {
                        state.fail(queued.try_error()->operation);
                    }
                    else
                    {
                        state.viewRequest = state.nextRequest++;
                        state.viewWriteEnd = state.endpoint.bytesWritten +
                                             (state.endpoint.outgoing.size() - state.endpoint.sent);
                        state.viewDeadline = GetTickCount64() + k_startTimeoutMs;
                    }
                }
            }
        }
        return Result<void>::success();
    }
    catch (...)
    {
        state.fail("Play.poll.exception");
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Play.poll.exception"});
    }
}

Result<void> PlayClient::stop()
{
    auto &state = *m_state;
    if (std::this_thread::get_id() != state.owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "Play.stop"});
    }
    if (state.state == PlayState::Stopping || !state.process.value)
    {
        return Result<void>::success();
    }
    try
    {
        auto queued = state.endpoint.queue(Message::Stop, 0, {});
        // Queue が満杯でも停止期限を設定し、操作不能な子を必ず Job から回収する
        state.state = PlayState::Stopping;
        // Stop 直前の要求への返信は Scene 本文を省略できる。終了確認までは復号用の前回値を維持し、
        // view_snapshot() の Running 判定で親の描画・Inspector からは即時に隠す
        state.wasStopRequested = true;
        state.stopTrace.requested = GetTickCount64();
        state.deadline = *state.stopTrace.requested + k_stopTimeoutMs;
        if (!queued.has_value())
        {
            return queued;
        }
        // 次の Editor 更新が重くても、停止要求そのものは今のフレームで届ける
        state.stopWriteEnd = state.endpoint.bytesWritten + state.endpoint.outgoing.size() - state.endpoint.sent;
        auto flushed = state.endpoint.flush_output();
        if (!flushed.has_value())
        {
            state.fail(flushed.try_error()->operation);
            return flushed;
        }
        if (state.endpoint.bytesWritten >= state.stopWriteEnd)
        {
            state.stopTrace.sent = GetTickCount64();
            state.deadline = *state.stopTrace.sent + k_stopTimeoutMs;
        }
        return Result<void>::success();
    }
    catch (...)
    {
        state.fail("Play.stop.exception");
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Play.stop.exception"});
    }
}

Result<void> PlayClient::reload_module(const Path &a_verifiedModule)
{
    auto &state = *m_state;
    if (std::this_thread::get_id() != state.owner)
        return Result<void>::failure({ErrorCategory::WrongThread, "Play.reload"});
    if (state.state != PlayState::Running || state.isDebug || state.reloadRequest || !state.nextRequest ||
        a_verifiedModule.utf8() != state.config.module.utf8())
        return Result<void>::failure({ErrorCategory::InvalidState, "Play.reload"});
    auto queued = state.endpoint.queue(Message::Reload, state.nextRequest, {});
    if (queued.has_value())
    {
        state.reloadRequest = state.nextRequest++;
        state.reloadError.clear();
    }
    return queued;
}

bool PlayClient::is_reloading() const noexcept
{
    return std::this_thread::get_id() == m_state->owner && m_state->reloadRequest &&
           m_state->state == PlayState::Running;
}

std::string_view PlayClient::reload_error() const noexcept
{
    return std::this_thread::get_id() == m_state->owner ? std::string_view(m_state->reloadError) : std::string_view{};
}

Result<std::uint64_t> PlayClient::set_property(std::string_view a_objectId, std::string_view a_scriptInstanceId,
                                               const ScriptPropertyValue &a_value)
{
    auto &state = *m_state;
    if (std::this_thread::get_id() != state.owner)
    {
        return Result<std::uint64_t>::failure({ErrorCategory::WrongThread, "Play.set_property"});
    }
    if (state.state != PlayState::Running || state.reloadRequest || !parse_scene_object_key(a_objectId) ||
        !is_valid_uuid_text(a_scriptInstanceId) || !is_valid_script_property_value(a_value) ||
        state.pending.size() + state.pendingTransforms.size() >= 256 || !state.nextRequest)
        return Result<std::uint64_t>::failure({ErrorCategory::InvalidArgument, "Play.set_property"});
    try
    {
        Writer payload;
        payload.text(a_objectId);
        payload.text(a_scriptInstanceId);
        payload.property(a_value);
        const auto request = state.nextRequest;
        state.pending.emplace(
            request,
            PlayPropertyAck{request, false, std::string(a_objectId), std::string(a_scriptInstanceId), a_value, {}});
        auto queued = state.endpoint.queue(Message::SetProperty, request, payload);
        if (!queued.has_value())
        {
            state.pending.erase(request);
        }
        else
        {
            ++state.nextRequest;
        }
        return queued.has_value() ? Result<std::uint64_t>::success(request)
                                  : Result<std::uint64_t>::failure(*queued.try_error());
    }
    catch (...)
    {
        state.pending.erase(state.nextRequest);
        return Result<std::uint64_t>::failure({ErrorCategory::PlatformFailure, "Play.set_property.exception"});
    }
}

Result<std::uint64_t> PlayClient::set_transform(std::string_view a_objectId, const math::floatTransform &a_transform)
{
    auto &state = *m_state;
    if (std::this_thread::get_id() != state.owner)
    {
        return Result<std::uint64_t>::failure({ErrorCategory::WrongThread, "Play.set_transform"});
    }
    if (state.state != PlayState::Running || !state.config.isEmbedded || !parse_scene_object_key(a_objectId) ||
        !a_transform.to_matrix().has_value() || state.pending.size() + state.pendingTransforms.size() >= 256 ||
        !state.nextRequest)
        return Result<std::uint64_t>::failure({ErrorCategory::InvalidArgument, "Play.set_transform"});
    try
    {
        Writer payload;
        payload.text(a_objectId);
        payload.transform(a_transform);
        const auto request = state.nextRequest;
        state.pendingTransforms.emplace(request,
                                        PlayTransformAck{request, false, std::string(a_objectId), a_transform, {}});
        auto queued = state.endpoint.queue(Message::SetTransform, request, payload);
        if (!queued.has_value())
        {
            state.pendingTransforms.erase(request);
        }
        else
        {
            ++state.nextRequest;
        }
        return queued.has_value() ? Result<std::uint64_t>::success(request)
                                  : Result<std::uint64_t>::failure(*queued.try_error());
    }
    catch (...)
    {
        state.pendingTransforms.erase(state.nextRequest);
        return Result<std::uint64_t>::failure({ErrorCategory::PlatformFailure, "Play.set_transform.exception"});
    }
}

Result<void> PlayClient::submit_display(const DisplaySettings &a_display)
{
    auto &state = *m_state;
    if (std::this_thread::get_id() != state.owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "Play.submit_display"});
    }
    if (state.state != PlayState::Running || !state.config.isEmbedded || !a_display.is_valid())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Play.submit_display"});
    }
    try
    {
        Writer payload;
        payload.text(serialize_display_settings(a_display));
        return state.endpoint.queue(Message::Display, 0, payload);
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Play.submit_display.exception"});
    }
}

/// @brief 変化のある時だけ機器の状態を同期する。送信失敗時は最後の予約値を変更しない
Result<void> PlayClient::submit_hardware(const HardwareSnapshot &a_hardware)
{
    auto &state = *m_state;
    if (std::this_thread::get_id() != state.owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "Play.submit_hardware"});
    }
    if (state.state != PlayState::Running || !state.config.isEmbedded)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Play.submit_hardware"});
    }
    if (state.lastHardware == a_hardware)
    {
        return Result<void>::success();
    }
    try
    {
        Writer payload;
        if (!payload.hardware(a_hardware))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Play.submit_hardware"});
        }
        auto queued = state.endpoint.queue(Message::Hardware, 0, payload);
        if (queued.has_value())
        {
            state.lastHardware = a_hardware;
        }
        return queued;
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Play.submit_hardware.exception"});
    }
}

Result<void> PlayClient::submit_input(const GameInputFrame &a_input)
{
    auto &state = *m_state;
    if (std::this_thread::get_id() != state.owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "Play.submit_input"});
    }
    if (state.state != PlayState::Running || !state.acceptsInput)
    {
        return Result<void>::success();
    }
    const auto hasEdge = [](std::uint8_t a_flags) { return (a_flags & (k_inputPressed | k_inputReleased)) != 0; };
    const auto pointer = a_input.isCaptured && a_input.hasPointer
                             ? std::optional{math::float2{a_input.pointerX, a_input.pointerY}}
                             : std::nullopt;
    if (a_input.isCaptured != state.isInputCaptured || pointer != state.inputPointer || a_input.didReset ||
        a_input.mouseDeltaX || a_input.mouseDeltaY || a_input.wheelX || a_input.wheelY ||
        std::ranges::any_of(a_input.keys, hasEdge) || std::ranges::any_of(a_input.buttons, hasEdge) ||
        (a_input.isCaptured && state.has_gamepad_changes(a_input)))
    {
        state.isInputCaptured = a_input.isCaptured;
        state.inputPointer = pointer;
        state.inputGamepads = a_input.isCaptured ? a_input.gamepads : decltype(state.inputGamepads){};
        state.pendingInput.merge(a_input);
        state.hasPendingInput = true;
    }
    try
    {
        return state.queue_input();
    }
    catch (...)
    {
        state.fail("Play.submit_input.exception");
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Play.submit_input.exception"});
    }
}

const PlayViewSnapshot *PlayClient::view_snapshot() const noexcept
{
    return std::this_thread::get_id() == m_state->owner && m_state->state == PlayState::Running && m_state->view
               ? &*m_state->view
               : nullptr;
}

PlayState PlayClient::state() const noexcept
{
    return m_state->state;
}
const std::vector<ScriptTypeDescriptor> &PlayClient::types() const noexcept
{
    return m_state->types;
}
PlayStopTrace PlayClient::stop_trace() const noexcept
{
    return m_state->stopTrace;
}

std::string_view PlayClient::error() const noexcept
{
    return m_state->error;
}
std::uint64_t PlayClient::session_id() const noexcept
{
    return m_state->endpoint.session;
}

std::uint32_t PlayClient::process_id() const noexcept
{
    return std::this_thread::get_id() == m_state->owner && m_state->process.value &&
                   WaitForSingleObject(m_state->process.value, 0) == WAIT_TIMEOUT
               ? GetProcessId(m_state->process.value)
               : 0;
}

bool PlayClient::is_debugging() const noexcept
{
    return std::this_thread::get_id() == m_state->owner && m_state->isDebug;
}

bool PlayClient::is_debugger_attached() const noexcept
{
    BOOL attached = FALSE;
    return std::this_thread::get_id() == m_state->owner && m_state->process.value &&
           CheckRemoteDebuggerPresent(m_state->process.value, &attached) && attached;
}
std::vector<PlayPropertyAck> PlayClient::take_acknowledgements()
{
    return std::exchange(m_state->acks, {});
}

std::vector<PlayTransformAck> PlayClient::take_transform_acknowledgements()
{
    if (std::this_thread::get_id() != m_state->owner)
    {
        return {};
    }
    return std::exchange(m_state->transformAcks, {});
}

const std::vector<std::string> &PlayClient::log_history() const noexcept
{
    return m_state->logHistory;
}

std::uint64_t PlayClient::dropped_logs() const noexcept
{
    return m_state->droppedLogs;
}

struct PlayServer::State final
{
    Endpoint endpoint;
    std::vector<std::uint64_t> sentScenes;
    // Script からは所有するデータだけを積み、Pipe への書き込みは Owner だけが行う
    std::mutex logMutex;
    Writer logEntries;
    std::uint32_t logCount = 0;
    std::uint64_t droppedLogs = 0;

    /// @brief 送信待ちの View があれば通知だけを次回に持ち越す
    void flush_logs(bool a_beforeError = false)
    {
        if (!a_beforeError && endpoint.outgoing.size() != endpoint.sent)
        {
            return;
        }
        const std::scoped_lock lock(logMutex);
        if (!logCount && !droppedLogs)
        {
            return;
        }
        Writer payload;
        payload.u64(droppedLogs);
        payload.u32(logCount);
        payload.bytes.insert(payload.bytes.end(), logEntries.bytes.begin(), logEntries.bytes.end());
        if (endpoint.queue(Message::ScriptLog, 0, payload).has_value())
        {
            logEntries.bytes.clear();
            logCount = 0;
            droppedLogs = 0;
        }
    }
    std::thread::id owner = std::this_thread::get_id();
    bool hasStart = false;
    DisplaySettings display;
    HardwareSnapshot hardware;
    bool isDebug = false;
    bool hasDebugWaiting = false;
    bool hasDebugContinued = false;
    bool hasReady = false;
    bool advertisesInput = false;
    std::uint64_t viewRequest = 0;
};

DisplaySettings PlayServer::initial_display() const noexcept
{
    return m_state->display;
}

/// @brief 受理した初期値を所有権のないポインターへ依存せずに返す
HardwareSnapshot PlayServer::initial_hardware() const noexcept
{
    return m_state->hardware;
}

PlayServer::PlayServer(ConstructionKey, std::unique_ptr<State> a_state) : m_state(std::move(a_state))
{
}
PlayServer::~PlayServer() = default;

Result<std::unique_ptr<PlayServer>> PlayServer::connect(std::string_view a_pipeName, std::uint64_t a_session,
                                                        bool a_isDebug)
{
    if (!a_pipeName.starts_with("\\\\.\\pipe\\CueEngine.Play.") || a_pipeName.size() > 200 || !a_session)
        return Result<std::unique_ptr<PlayServer>>::failure({ErrorCategory::InvalidArgument, "Play.pipe_name"});
    auto name = utf8_to_utf16(a_pipeName);
    if (!name.has_value())
    {
        return Result<std::unique_ptr<PlayServer>>::failure(*name.try_error());
    }
    try
    {
        auto state = std::make_unique<State>();
        state->isDebug = a_isDebug;
        state->advertisesInput = a_pipeName.ends_with(k_inputPipeSuffix);
        state->endpoint.pipe = Handle(CreateFileW(name.try_value()->c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                                  OPEN_EXISTING, 0, nullptr));
        if (state->endpoint.pipe.value == INVALID_HANDLE_VALUE)
        {
            return Result<std::unique_ptr<PlayServer>>::failure(transport_error("Play.open_pipe"));
        }
        DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
        if (!SetNamedPipeHandleState(state->endpoint.pipe.value, &mode, nullptr, nullptr))
        {
            return Result<std::unique_ptr<PlayServer>>::failure(transport_error("Play.pipe_mode"));
        }
        state->endpoint.isConnected = true;
        state->endpoint.session = a_session;
        return Result<std::unique_ptr<PlayServer>>::success(
            std::make_unique<PlayServer>(ConstructionKey{}, std::move(state)));
    }
    catch (...)
    {
        return Result<std::unique_ptr<PlayServer>>::failure({ErrorCategory::PlatformFailure, "Play.connect.exception"});
    }
}

Result<std::vector<PlayCommand>> PlayServer::poll()
{
    if (std::this_thread::get_id() != m_state->owner)
    {
        return Result<std::vector<PlayCommand>>::failure({ErrorCategory::WrongThread, "PlayServer.poll"});
    }
    try
    {
        auto packets = m_state->endpoint.pump();
        // View が毎回届く場合も、直前の応答を送り切った時点で通知を予約する
        m_state->flush_logs();
        if (!packets.has_value())
        {
            return Result<std::vector<PlayCommand>>::failure(*packets.try_error());
        }
        if (m_state->endpoint.isClosed && packets.try_value()->empty() && m_state->endpoint.incoming.empty())
            return Result<std::vector<PlayCommand>>::failure(
                {ErrorCategory::PlatformFailure, "Play.parent_closed", ERROR_BROKEN_PIPE});
        std::vector<PlayCommand> commands;
        for (const auto &packet : *packets.try_value())
        {
            PlayCommand command;
            command.requestId = packet.request;
            Reader reader{packet.payload.data(), packet.payload.size()};
            if (packet.kind == Message::Start && !m_state->hasStart && packet.request == 0)
            {
                command.kind = PlayCommand::Kind::Start;
                command.sceneText = reader.text(Scene::k_maxFileBytes);
                const auto display = parse_display_settings(reader.text(128));
                if (!display)
                {
                    return Result<std::vector<PlayCommand>>::failure({ErrorCategory::InvalidArgument, "Play.display"});
                }
                command.hardware = reader.hardware();
                if (!reader.complete())
                {
                    return Result<std::vector<PlayCommand>>::failure({ErrorCategory::InvalidArgument, "Play.hardware"});
                }
                m_state->hardware = command.hardware;
                m_state->display = *display;
                m_state->hasStart = true;
            }
            else if (packet.kind == Message::Stop && packet.request == 0)
            {
                command.kind = PlayCommand::Kind::Stop;
            }
            else if (packet.kind == Message::ContinueDebug && packet.request == 0 && m_state->isDebug &&
                     m_state->hasDebugWaiting && m_state->hasStart && !m_state->hasDebugContinued)
            {
                if (!IsDebuggerPresent())
                    return Result<std::vector<PlayCommand>>::failure(
                        {ErrorCategory::InvalidState, "Play.debugger_not_attached"});
                command.kind = PlayCommand::Kind::ContinueDebug;
                m_state->hasDebugContinued = true;
            }
            else if (packet.kind == Message::Reload && packet.request && m_state->hasReady && !m_state->isDebug)
            {
                command.kind = PlayCommand::Kind::Reload;
            }
            else if (packet.kind == Message::SetProperty && m_state->hasStart && packet.request != 0)
            {
                command.kind = PlayCommand::Kind::SetProperty;
                command.objectId = reader.text(128);
                command.scriptInstanceId = reader.text(128);
                command.value = reader.property();
                if (!parse_scene_object_key(command.objectId) || !is_valid_uuid_text(command.scriptInstanceId))
                {
                    reader.valid = false;
                }
            }
            else if (packet.kind == Message::RequestView && m_state->hasReady && packet.request != 0 &&
                     !m_state->viewRequest)
            {
                command.kind = PlayCommand::Kind::RequestView;
                m_state->viewRequest = packet.request;
            }
            else if (packet.kind == Message::SetTransform && m_state->hasReady && packet.request != 0)
            {
                command.kind = PlayCommand::Kind::SetTransform;
                command.objectId = reader.text(128);
                command.transform = reader.transform();
                if (!parse_scene_object_key(command.objectId))
                {
                    reader.valid = false;
                }
            }
            else if (packet.kind == Message::Display && m_state->hasReady && packet.request == 0)
            {
                command.kind = PlayCommand::Kind::Display;
                const auto settings = parse_display_settings(reader.text(128));
                if (!settings)
                {
                    return Result<std::vector<PlayCommand>>::failure({ErrorCategory::InvalidArgument, "Play.display"});
                }
                command.display = *settings;
            }
            else if (packet.kind == Message::Hardware && m_state->hasReady && packet.request == 0)
            {
                command.kind = PlayCommand::Kind::Hardware;
                command.hardware = reader.hardware();
            }
            else if (packet.kind == Message::Input && m_state->hasReady && m_state->advertisesInput &&
                     packet.request == 0)
            {
                command.kind = PlayCommand::Kind::Input;
                command.input = reader.input();
            }
            else
            {
                return Result<std::vector<PlayCommand>>::failure({ErrorCategory::InvalidArgument, "Play.command"});
            }
            if (!reader.complete())
                return Result<std::vector<PlayCommand>>::failure(
                    {ErrorCategory::InvalidArgument, "Play.command_payload"});
            commands.push_back(std::move(command));
        }
        return Result<std::vector<PlayCommand>>::success(std::move(commands));
    }
    catch (...)
    {
        return Result<std::vector<PlayCommand>>::failure({ErrorCategory::PlatformFailure, "PlayServer.poll.exception"});
    }
}

Result<void> PlayServer::reject_reload(std::uint64_t a_request, std::string_view a_error)
{
    if (std::this_thread::get_id() != m_state->owner || !a_request || !m_state->hasReady)
        return Result<void>::failure({ErrorCategory::InvalidState, "PlayServer.reject_reload"});
    Writer payload;
    payload.text(a_error.empty() || a_error.size() > 4096 ? std::string_view("Play.reload_rejected") : a_error);
    return m_state->endpoint.queue(Message::ReloadRejected, a_request, payload);
}

Result<void> PlayServer::send_types(const std::vector<ScriptTypeDescriptor> &a_types, std::uint64_t a_reloadRequest)
{
    if (std::this_thread::get_id() != m_state->owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "PlayServer.send_types"});
    }
    if (a_types.size() > 256)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Play.types_limit"});
    }
    if (m_state->isDebug && !m_state->hasDebugContinued)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Play.debug_not_continued"});
    }
    Writer payload;
    payload.u32(static_cast<std::uint32_t>(a_types.size()));
    for (const auto &type : a_types)
    {
        if (type.properties.size() > 64)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Play.properties_limit"});
        }
        payload.text(type.typeId);
        payload.text(type.displayName);
        payload.u32(type.schemaVersion);
        payload.u32(static_cast<std::uint32_t>(type.properties.size()));
        for (const auto &property : type.properties)
        {
            payload.property(property.default_value());
            payload.text(property.displayName);
            payload.u32(property.access.isEditable ? 1u : 0u);
            payload.u32(property.access.isPersistent ? 1u : 0u);
            payload.u64(std::bit_cast<std::uint64_t>(property.range.minimum));
            payload.u64(std::bit_cast<std::uint64_t>(property.range.maximum));
            payload.u32(property.range.isInteger ? 1u : 0u);
            const auto &info = property.presentation;
            payload.u32(info.isHidden ? 1u : 0u);
            payload.u32(info.elementIndex);
            payload.u32(info.elementCount);
            payload.text(info.heading);
            payload.text(info.description);
            payload.text(info.previousId);
            if (property.kind == ScriptPropertyKind::Asset)
            {
                payload.u32(static_cast<std::uint32_t>(property.assetKind));
            }
            if (property.kind == ScriptPropertyKind::Enum)
            {
                payload.u32(static_cast<std::uint32_t>(property.options.size()));
                for (const auto &option : property.options)
                {
                    payload.text(option.id);
                    payload.text(option.displayName);
                }
            }
        }
    }
    return m_state->endpoint.queue(Message::Types, a_reloadRequest, payload);
}

Result<void> PlayServer::send_ready()
{
    if (std::this_thread::get_id() != m_state->owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "PlayServer.send_ready"});
    }
    if (m_state->isDebug && !m_state->hasDebugContinued)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Play.debug_not_continued"});
    }
    Writer payload;
    if (m_state->advertisesInput)
    {
        payload.u32(k_inputSchema);
    }
    auto queued = m_state->endpoint.queue(Message::Ready, 0, payload);
    if (queued.has_value())
    {
        m_state->hasReady = true;
    }
    return queued;
}

Result<void> PlayServer::send_debug_waiting()
{
    if (std::this_thread::get_id() != m_state->owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "PlayServer.send_debug_waiting"});
    }
    if (!m_state->isDebug || m_state->hasDebugWaiting)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Play.debug_not_waiting"});
    }
    auto queued = m_state->endpoint.queue(Message::DebugWaiting, 0, {});
    if (queued.has_value())
    {
        m_state->hasDebugWaiting = true;
    }
    return queued;
}

Result<void> PlayServer::send_ack(const PlayPropertyAck &a_ack)
{
    if (std::this_thread::get_id() != m_state->owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "PlayServer.send_ack"});
    }
    Writer payload;
    payload.u32(a_ack.isAccepted ? 1 : 0);
    payload.text(a_ack.objectId);
    payload.text(a_ack.scriptInstanceId);
    payload.property(a_ack.value);
    payload.text(a_ack.error);
    return m_state->endpoint.queue(Message::Ack, a_ack.requestId, payload);
}

Result<void> PlayServer::send_view(std::uint64_t a_requestId, const PlayViewSnapshot &a_snapshot)
{
    if (std::this_thread::get_id() != m_state->owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "PlayServer.send_view"});
    }
    if (!a_requestId || a_requestId != m_state->viewRequest || !m_state->hasReady)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "PlayServer.view_request"});
    }
    try
    {
        if (!is_valid_view(a_snapshot))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "PlayServer.view_payload"});
        }
        Writer payload;
        payload.u64(a_snapshot.tick);
        payload.u64(a_snapshot.displayRevision);
        payload.text(serialize_display_settings(a_snapshot.display));
        payload.u32(a_snapshot.hasAudioOutput ? 1u : 0u);
        payload.u64(std::bit_cast<std::uint64_t>(a_snapshot.render.animationTimeSeconds));
        payload.u32(a_snapshot.render.camera ? 1 : 0);
        if (const auto &camera = a_snapshot.render.camera)
        {
            payload.matrix(camera->view);
            payload.real(camera->verticalFovRadians);
            payload.real(camera->nearClip);
            payload.real(camera->farClip);
        }
        payload.u32(static_cast<std::uint32_t>(a_snapshot.render.objects.size()));
        for (const auto &object : a_snapshot.render.objects)
        {
            payload.matrix(object.world);
            payload.text(object.meshId);
            payload.u32(object.modelMeshIndex ? 1u : 0u);
            if (object.modelMeshIndex)
            {
                payload.u32(*object.modelMeshIndex);
            }
            payload.text(object.materialId ? std::string_view(*object.materialId) : std::string_view{});
            payload.text(object.textureOverride ? std::string_view(object.textureOverride->assetId) : std::string_view{});
            payload.u32(object.baseColorOverride ? 1u : 0u);
            if (object.baseColorOverride)
            {
                for (const auto channel : *object.baseColorOverride)
                {
                    payload.real(channel);
                }
            }
            payload.u32(static_cast<std::uint32_t>(object.materialSlotOverrides.size()));
            for (const auto &entry : object.materialSlotOverrides)
            {
                payload.text(entry.slotId);
                payload.text(entry.materialAssetId);
            }
            // PlayHost の所有値だけを渡し、命令位置は描画側の最新の材質定義から求める
            payload.u32(static_cast<std::uint32_t>(object.materialParameters.size()));
            for (const auto &entry : object.materialParameters)
            {
                payload.text(entry.slotId);
                payload.text(entry.materialId);
                payload.text(entry.name);
                payload.u32(entry.width);
                for (const float value : entry.value)
                {
                    payload.real(value);
                }
            }
            payload.u32(object.animation ? 1u : 0u);
            if (const auto &animation = object.animation)
            {
                const auto &playback = animation->playback;
                const auto &steps = animation->interruptedPose;
                const auto &motion = animation->motion;
                const bool hasBlend = motion.blend || motion.fromBlend ||
                    (steps && std::ranges::any_of(*steps, [](const auto &a_step) { return a_step.blend != nullptr; }));
                payload.u32(playback.clip);
                payload.u32((playback.isPlaying ? 1u : 0u) | (playback.isLooping ? 2u : 0u) |
                            (animation->hasRuntimeTransition ? 4u : 0u) | (animation->fromLoops ? 8u : 0u) |
                            (hasBlend ? k_animationBlendFlag : 0u) |
                            (animation->controllerState ? k_animationStateFlag : 0u));
                payload.u32(playback.fromClip ? *playback.fromClip : (std::numeric_limits<std::uint32_t>::max)());
                payload.real(playback.startSeconds);
                payload.real(playback.speed);
                payload.real(playback.transitionSeconds);
                payload.u64(std::bit_cast<std::uint64_t>(animation->elapsedSeconds));
                payload.u64(std::bit_cast<std::uint64_t>(animation->fromStartSeconds));
                payload.real(animation->fromSpeed);
                payload.u64(std::bit_cast<std::uint64_t>(animation->layerOffsetSeconds));
                if (animation->controllerState)
                {
                    payload.u32(*animation->controllerState);
                }
                payload.u32(motion.walkClip);
                payload.u32(motion.runClip);
                payload.real(motion.runWeight);
                // 再生側で決定済みの重みを送る。パラメーターや遷移条件を Editor 側で再評価しない
                const auto writeBlend = [&](const std::shared_ptr<const AnimationBlendSamples> &a_blend)
                {
                    if (!hasBlend)
                    {
                        return;
                    }
                    payload.u32(a_blend ? static_cast<std::uint32_t>(a_blend->size()) : 0u);
                    if (a_blend)
                    {
                        for (const auto &sample : *a_blend)
                        {
                            payload.u32(sample.clip);
                            payload.real(sample.weight);
                        }
                    }
                };
                writeBlend(motion.blend);
                writeBlend(motion.fromBlend);
                payload.u32(motion.actionLayer ? *motion.actionLayer + 1u : 0u);
                payload.u64(std::bit_cast<std::uint64_t>(motion.actionSeconds));
                payload.u32(motion.extractedRoot ? *motion.extractedRoot + 1u : 0u);
                payload.u32(motion.feet ? 1u : 0u);
                if (motion.feet)
                {
                    for (const auto &target : *motion.feet)
                    {
                        payload.u32(target.ankle);
                        payload.real(target.weight);
                        for (const auto value : target.offset)
                        {
                            payload.real(value);
                        }
                        for (const auto value : target.normal)
                        {
                            payload.real(value);
                        }
                    }
                }
                payload.u32(steps ? static_cast<std::uint32_t>(steps->size()) : 0u);
                if (steps)
                {
                    for (const auto &step : *steps)
                    {
                        payload.u32(step.clip);
                        payload.u32(step.isLooping ? 1u : 0u);
                        payload.u64(std::bit_cast<std::uint64_t>(step.seconds));
                        payload.real(step.weight);
                        writeBlend(step.blend);
                    }
                }
                payload.u32(playback.layers ? static_cast<std::uint32_t>(playback.layers->size()) : 0u);
                if (playback.layers)
                {
                    for (const auto &layer : *playback.layers)
                    {
                        payload.u32(layer.clip);
                        payload.u32((layer.isLooping ? 1u : 0u) | (layer.isAdditive ? 2u : 0u) |
                                    (layer.isTriggered ? 4u : 0u) | (layer.canInterrupt ? 8u : 0u));
                        payload.real(layer.startSeconds);
                        payload.real(layer.speed);
                        payload.real(layer.weight);
                        payload.real(layer.fadeSeconds);
                        payload.u32(static_cast<std::uint32_t>(layer.mask.size()));
                        payload.u32(layer.priority);
                        for (const auto weight : layer.mask)
                        {
                            payload.real(weight);
                        }
                    }
                }
            }
            if (payload.bytes.size() > k_maxMessageBytes)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "PlayServer.view_size"});
            }
        }
        payload.u32(static_cast<std::uint32_t>(a_snapshot.render.objectIds.size()));
        for (const auto &objectId : a_snapshot.render.objectIds)
        {
            payload.text(objectId);
        }
        payload.u32(static_cast<std::uint32_t>(a_snapshot.transforms.size()));
        for (const auto &object : a_snapshot.transforms)
        {
            payload.text(object.objectId);
            payload.transform(object.transform);
            if (payload.bytes.size() > k_maxMessageBytes)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "PlayServer.view_size"});
            }
        }
        const auto writeFour = [&](const std::array<float, 4> &a_values)
        {
            for (const auto value : a_values)
            {
                payload.real(value);
            }
        };
        payload.u32(static_cast<std::uint32_t>(a_snapshot.render.gameUi.size()));
        for (const auto &widget : a_snapshot.render.gameUi)
        {
            payload.u32(static_cast<std::uint32_t>(widget.kind));
            for (const auto value : widget.rect)
            {
                payload.real(value);
            }
            payload.text(widget.text);
            payload.real(widget.fraction);
            payload.u32(widget.isHovered ? 1u : 0u);
            payload.text(widget.textureAssetId);
            payload.u32(widget.style ? 1u : 0u);
            if (widget.style)
            {
                const auto &style = *widget.style;
                writeFour(style.background);
                writeFour(style.text);
                writeFour(style.border);
                writeFour(style.fill);
                payload.real(style.borderWidth);
                payload.real(style.radius);
                payload.real(style.padding);
                payload.real(style.opacity);
            }
        }
        payload.u32(static_cast<std::uint32_t>(a_snapshot.render.gameUiShapes.size()));
        for (const auto &shape : a_snapshot.render.gameUiShapes)
        {
            payload.u32(static_cast<std::uint32_t>(shape.kind));
            writeFour(shape.geometry);
            writeFour(shape.color);
            payload.real(shape.thickness);
            payload.u32(shape.layer);
            if (shape.kind == GameUiShapeKind::Polygon)
            {
                payload.u32(static_cast<std::uint32_t>(shape.points.size()));
                for (const auto &[x, y] : shape.points)
                {
                    payload.real(x);
                    payload.real(y);
                }
            }
            else if (shape.kind == GameUiShapeKind::Image)
            {
                payload.text(shape.textureAssetId);
                payload.real(shape.rotationDegrees);
                payload.real(shape.pivot[0]);
                payload.real(shape.pivot[1]);
                writeFour(shape.slices);
            }
        }
        const auto &ambient = a_snapshot.render.ambientLight;
        payload.u32(ambient ? 1u : 0u);
        if (ambient)
        {
            payload.vector3(ambient->color);
            payload.real(ambient->intensity);
        }
        payload.u32(static_cast<std::uint32_t>(a_snapshot.render.pointLights.size()));
        for (const auto &light : a_snapshot.render.pointLights)
        {
            payload.vector3(light.position);
            payload.real(light.range);
            payload.vector3(light.color);
            payload.real(light.intensity);
            payload.u32(light.castsShadow);
        }
        payload.u32(static_cast<std::uint32_t>(a_snapshot.render.directionalLights.size()));
        for (const auto &light : a_snapshot.render.directionalLights)
        {
            // 影の設定も転送し、Play 中の Scene View と Game View へ反映する
            payload.vector3(light.direction);
            payload.real(light.intensity);
            payload.vector3(light.color);
            payload.u32(light.castsShadow);
        }
        payload.u32(static_cast<std::uint32_t>(a_snapshot.render.spotLights.size()));
        for (const auto &light : a_snapshot.render.spotLights)
        {
            payload.vector3(light.position);
            payload.real(light.range);
            payload.vector3(light.color);
            payload.real(light.intensity);
            payload.vector3(light.direction);
            payload.real(light.cosOuterAngle);
            payload.real(light.cosInnerAngle);
            payload.u32(light.castsShadow);
        }
        payload.u32(static_cast<std::uint32_t>(a_snapshot.render.decals.size()));
        for (const auto &decal : a_snapshot.render.decals)
        {
            payload.matrix(decal.world);
            payload.text(decal.materialId);
        }
        payload.u32(static_cast<std::uint32_t>(a_snapshot.render.effectEmitters.size()));
        for (const auto &emitter : a_snapshot.render.effectEmitters)
        {
            payload.vector3(emitter.origin);
            payload.vector3(emitter.direction);
            payload.real(emitter.ageSeconds);
            payload.real(emitter.lifetimeSeconds);
            payload.real(emitter.speed);
            payload.real(emitter.size);
            for (const auto channel : emitter.color)
            {
                payload.real(channel);
            }
            payload.u32(emitter.count);
            payload.u32(emitter.seed);
            payload.real(emitter.playback.startDelay);
            payload.real(emitter.playback.emissionDuration);
            payload.u32(emitter.playback.emissionRate);
            payload.u32(emitter.playback.isLooping ? 1u : 0u);
            payload.u32(static_cast<std::uint32_t>(emitter.blendMode));
            payload.u32(static_cast<std::uint32_t>(emitter.renderMode));
            payload.real(emitter.motion.drag);
            payload.real(emitter.motion.noise);
            payload.real(emitter.motion.attractor);
            const auto &particle = emitter.particles;
            payload.real(particle.gravity);
            payload.real(particle.spread);
            payload.real(particle.endSize);
            payload.real(particle.endOpacity);
            payload.real(particle.emissive);
            payload.real(particle.beamLength);
            payload.real(particle.ringRadius);
            payload.real(particle.spin);
            payload.real(particle.softness);
            payload.real(particle.jitter);
            payload.u32(particle.collidesWithFloor ? 1u : 0u);
            for (const auto value : particle.endTint)
            {
                payload.real(value);
            }
            for (const auto &sample : emitter.particleGradient)
            {
                for (const auto value : sample)
                {
                    payload.real(value);
                }
            }
            for (const auto value : emitter.particleSizeCurve)
            {
                payload.real(value);
            }
            payload.u64(emitter.instanceKey);
            payload.u64(std::bit_cast<std::uint64_t>(emitter.elapsedSeconds));
            payload.u64(emitter.eventSourceKey);
            payload.u32(emitter.preserveHistory ? 1u : 0u);
            const auto &advanced = emitter.advanced;
            payload.u32(advanced.worldSpace ? 1u : 0u);
            payload.u32(advanced.columns);
            payload.u32(advanced.rows);
            payload.real(advanced.fps);
            payload.u32(advanced.loopAtlas ? 1u : 0u);
            payload.u32(advanced.depthCollision ? 1u : 0u);
            payload.real(advanced.restitution);
            payload.u32(advanced.eventSource);
            payload.u32(static_cast<std::uint32_t>(advanced.trigger));
            payload.u32(advanced.childCount);
            payload.real(advanced.trailSeconds);
            payload.u32(advanced.segments);
            payload.real(advanced.beamNoise);
            payload.real(advanced.beamFrequency);
            payload.real(advanced.endWidth);
            payload.real(advanced.softDistance);
            payload.real(advanced.distortion);
            payload.real(advanced.lighting);
            payload.real(advanced.lodStart);
            payload.real(advanced.lodEnd);
            payload.real(advanced.maxDistance);
            payload.real(advanced.boundsRadius);
            payload.u32(advanced.priority);
            payload.u32(static_cast<std::uint32_t>(emitter.lifetimeTable.size()));
            for (const auto &row : emitter.lifetimeTable)
            {
                for (const auto value : row)
                {
                    payload.real(value);
                }
            }
            for (const auto *reference : {&emitter.textureAssetId, &emitter.modelAssetId, &emitter.materialAssetId})
            {
                payload.text(reference->value_or(std::string{}));
            }
        }
        payload.u32(static_cast<std::uint32_t>(a_snapshot.render.lines.size()));
        for (const auto &line : a_snapshot.render.lines)
        {
            payload.vector3(line.start);
            payload.vector3(line.end);
            payload.real(line.color.x);
            payload.real(line.color.y);
            payload.real(line.color.z);
            payload.real(line.color.w);
        }
        // 前の応答を受け取るまで次の要求は来ない。変更のない定義の再送と再解析を避ける
        std::vector<std::uint64_t> sent;
        payload.u32(a_snapshot.hasStartupScene ? 1u : 0u);
        payload.u32(static_cast<std::uint32_t>(a_snapshot.loadedScenes.size()));
        for (const auto &scene : a_snapshot.loadedScenes)
        {
            sent.push_back(scene.ticket);
            payload.u64(scene.ticket);
            if (std::ranges::binary_search(m_state->sentScenes, scene.ticket))
            {
                payload.text("");
                continue;
            }
            auto source = scene.definition->serialize();
            if (!source.has_value())
            {
                return Result<void>::failure(*source.try_error());
            }
            if (source.try_value()->size() > k_maxMessageBytes ||
                payload.bytes.size() > k_maxMessageBytes - source.try_value()->size())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "PlayServer.view_size"});
            }
            payload.text(*source.try_value());
        }
        auto queued = m_state->endpoint.queue(Message::View, a_requestId, payload);
        if (queued.has_value())
        {
            m_state->sentScenes = std::move(sent);
            m_state->viewRequest = 0;
        }
        return queued;
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "PlayServer.send_view.exception"});
    }
}

Result<void> PlayServer::send_transform_ack(const PlayTransformAck &a_ack)
{
    if (std::this_thread::get_id() != m_state->owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "PlayServer.send_transform_ack"});
    }
    if (!a_ack.requestId || !parse_scene_object_key(a_ack.objectId) || !a_ack.transform.to_matrix().has_value() ||
        a_ack.error.size() > 4096 || (!a_ack.error.empty() && !is_valid_utf8_text(a_ack.error)))
        return Result<void>::failure({ErrorCategory::InvalidArgument, "PlayServer.transform_ack"});
    try
    {
        Writer payload;
        payload.u32(a_ack.isAccepted ? 1 : 0);
        payload.text(a_ack.objectId);
        payload.transform(a_ack.transform);
        payload.text(a_ack.error);
        return m_state->endpoint.queue(Message::TransformAck, a_ack.requestId, payload);
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "PlayServer.send_transform_ack.exception"});
    }
}

void PlayServer::notify_log(const ScriptDiagnostic &a_diagnostic) noexcept
{
    const std::scoped_lock lock(m_state->logMutex);
    if (m_state->logCount >= k_logBatchLimit || a_diagnostic.severity >= k_logLevels.size() ||
        a_diagnostic.text.size() > 4096 || a_diagnostic.typeId.size() > 4096 || a_diagnostic.instanceId.size() > 128)
    {
        ++m_state->droppedLogs;
        return;
    }
    auto &entries = m_state->logEntries;
    const auto previous = entries.bytes.size();
    try
    {
        entries.u32(a_diagnostic.severity);
        entries.text(a_diagnostic.typeId);
        entries.text(a_diagnostic.instanceId);
        entries.text(a_diagnostic.text);
        ++m_state->logCount;
    }
    catch (...)
    {
        // 診断用メモリの確保失敗でゲームを止めず、未完成の 1 件だけ破棄する
        entries.bytes.resize(previous);
        ++m_state->droppedLogs;
    }
}

Result<void> PlayServer::send_error(std::string_view a_message)
{
    if (std::this_thread::get_id() != m_state->owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "PlayServer.send_error"});
    }
    Writer payload;
    m_state->flush_logs(true);
    payload.text(a_message.substr(0, 4096));
    return m_state->endpoint.queue(Message::Error, 0, payload);
}

bool PlayServer::has_pending_output() const noexcept
{
    const std::scoped_lock lock(m_state->logMutex);
    return m_state->logCount || m_state->droppedLogs || m_state->endpoint.sent < m_state->endpoint.outgoing.size();
}
} // namespace cue
