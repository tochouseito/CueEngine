#pragma once

#include <chrono>
#include <cstdint>
#include <source_location>
#include <span>
#include <string_view>

namespace cue
{
/// @brief 同じ更新で公開中の全プールの合計。増設と枯渇は各プールの作成以降の累計
struct TracyObjectPoolWork final
{
    std::uint64_t pools = 0;
    std::uint64_t instances = 0;
    std::uint64_t inUse = 0;
    std::uint64_t available = 0;
    std::uint64_t pending = 0;
    std::uint64_t expansions = 0;
    std::uint64_t exhaustions = 0;
};

/// @brief Compute が書き直す粒子 Slot の内訳。生存数の取得に必要な GPU 読み戻しは行わない
struct TracyEffectWork final
{
    std::uint32_t emitters = 0;
    std::uint64_t skippedEmitters = 0;
    std::uint32_t sprites = 0;
    std::uint32_t meshes = 0;
    std::uint32_t trails = 0;
    std::uint32_t ribbons = 0;
    std::uint32_t beams = 0;
    std::uint32_t rings = 0;
    std::uint32_t previewPoints = 0;
    std::uint32_t previewSpots = 0;
};

namespace tracy_profiling_detail
{
#if defined(CUE_ENABLE_TRACYX)
/// @brief 外部 Header の型を公開せず、開始した Zone を同じ Thread で閉じる
struct Zone final
{
    std::uint32_t id = 0;
    std::int32_t active = 0;
    std::uint64_t connectionId = 0;
};

/// @brief 区間の呼出位置と論理 Frame を Tracy Client へ渡す
[[nodiscard]] Zone begin_zone(const char *a_name, std::uint64_t a_frame, std::source_location a_location) noexcept;

/// @brief 切断済みの接続には終了 Event を送らず、開始した Zone だけを閉じる
void end_zone(Zone &a_zone) noexcept;
#endif
} // namespace tracy_profiling_detail

#if defined(CUE_ENABLE_TRACYX)
/// @brief 終了時の GPU 計測など、接続中だけ必要な処理を判定する
[[nodiscard]] bool tracy_is_connected() noexcept;

/// @brief 1 始まりの更新番号に貸出統計と CPU メモリ統計を関連付ける
void trace_tracy_pool_work(std::uint64_t a_tick, const TracyObjectPoolWork &a_work) noexcept;

/// @brief 接続の切替を検出し、再接続後の Capture にも Graph 定義を送る
[[nodiscard]] std::uint64_t tracy_connection_id() noexcept;

/// @brief Graph の記録を Tracy へ複写する。文字列は呼出中だけ借用し、切断時は出力しない
void trace_tracy_graph(std::string_view a_record) noexcept;

/// @brief ユーザー指定間隔で同一 Render Thread の先頭一回だけ画像を予約する
[[nodiscard]] std::uint64_t reserve_tracy_image(std::uint64_t a_frame) noexcept;

/// @brief 完了した描画枠を元の FrameMark に帰属させる。切断・過大な遅延時は破棄する
void trace_tracy_image(std::uint64_t a_serial, std::uint64_t a_connection, std::span<const std::uint32_t> a_rgba,
                       std::uint16_t a_width, std::uint16_t a_height) noexcept;

/// @brief Render の開始を FrameMark として通知し、Agent へ同じ境界の時刻を渡す
/// 同じ FrameController の Render Thread から、論理 Frame ごとに一度だけ呼ぶ
void mark_tracy_frame(std::uint64_t a_frame) noexcept;

/// @brief 完了済み GPU Pass の時間と提出時の Frame を渡す。追加 Query や GPU 待機は行わない
void trace_tracy_gpu_pass(std::string_view a_pass, std::uint64_t a_frame,
                         std::chrono::nanoseconds a_duration) noexcept;

/// @brief ビューごとの間接描画候補数を、提出先の論理 Frame と設定値に対応づける
void trace_tracy_draw_candidates(const char *a_view, std::uint64_t a_frame, const char *a_culling,
                                std::uint32_t a_candidatesBeforeCulling,
                                std::uint32_t a_candidatesAfterCulling) noexcept;

/// @brief 実際に選択した Index 範囲から得た三角形数を View と論理 Frame に対応づける
void trace_tracy_scene_triangles(const char *a_view, std::uint64_t a_frame, std::uint64_t a_triangles) noexcept;

/// @brief Scene と Game の共有粒子と、Effect Preview の独立した粒子を区別する
void trace_tracy_effect_work(std::uint64_t a_frame, bool a_preview, const TracyEffectWork &a_work) noexcept;

/// @brief CPU 候補準備・間接引数生成の時間と実際の転送量を論理 Frame に関連付ける
void trace_tracy_scene_work(std::uint64_t a_frame, const char *a_culling, const char *a_indirectBuild,
                           std::chrono::nanoseconds a_prepareTime, std::chrono::nanoseconds a_indirectTime,
                           std::uint64_t a_uploadBytes) noexcept;
#else
/// @brief TracyX を含まない Build に接続は存在しない
[[nodiscard]] constexpr bool tracy_is_connected() noexcept { return false; }

/// @brief TracyX を含まない構成ではプール計測を行わない
inline void trace_tracy_pool_work(std::uint64_t, const TracyObjectPoolWork &) noexcept {}

/// @brief 計測なしの Build で FrameController の呼出を残さない
inline void mark_tracy_frame(std::uint64_t) noexcept {}

/// @brief 計測なしの Build で GPU 時間の出力を残さない
inline void trace_tracy_gpu_pass(std::string_view, std::uint64_t, std::chrono::nanoseconds) noexcept {}

/// @brief 計測なしの Build で描画候補の出力を残さない
inline void trace_tracy_draw_candidates(const char *, std::uint64_t, const char *, std::uint32_t, std::uint32_t) noexcept {}

/// @brief 計測なしの Build で三角形数を出力しない
inline void trace_tracy_scene_triangles(const char *, std::uint64_t, std::uint64_t) noexcept {}

/// @brief 計測なしの Build で粒子の統計を出力しない
inline void trace_tracy_effect_work(std::uint64_t, bool, const TracyEffectWork &) noexcept {}

/// @brief 計測なしの Build で Scene の内訳を出力しない
inline void trace_tracy_scene_work(std::uint64_t, const char *, const char *, std::chrono::nanoseconds,
                                   std::chrono::nanoseconds, std::uint64_t) noexcept {}
#endif
} // namespace cue
