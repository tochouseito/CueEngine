#pragma once

#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <utility>

#include <Foundation/Error.h>
#include <Script/Abi.h>

namespace cue
{
/// @brief 生成元の C# メソッドと実行行を保持する。コールバック中だけ API と定数文字列を借用する
class ScriptCallFrame final
{
  public:
    /// @brief ネイティブデバッガーと同じソース位置で CPU 区間を開始する。未接続なら計測を省く
    ScriptCallFrame(const CueScriptEngineApi *a_api, CueScriptInstance a_instance, std::string_view a_name,
                    std::string_view a_path, std::uint32_t a_line) noexcept
        : m_name(a_name), m_path(a_path), m_line(a_line)
    {
        if (a_api && a_api->structSize >= sizeof(CueScriptEngineApi) && a_api->script_profile)
        {
            m_cpu = {a_instance, borrow(a_name), borrow(a_path), a_line};
            a_api->script_profile(a_api->context, &m_cpu, 1);
            if (m_cpu.active)
            {
                m_api = a_api;
            }
        }
    }

    ScriptCallFrame(const ScriptCallFrame &) = delete;
    ScriptCallFrame &operator=(const ScriptCallFrame &) = delete;

    /// @brief 例外をまたいでも開始済みの区間を閉じる
    ~ScriptCallFrame() noexcept
    {
        if (m_api)
        {
            m_api->script_profile(m_api->context, &m_cpu, 0);
        }
    }

    /// @brief 各文の手前で元の行番号だけを更新する
    void at(std::uint32_t a_line) noexcept
    {
        m_line = a_line;
    }

    /// @brief 例外の発生箇所から外側へ呼び出し履歴を加える。通常実行時は文字列を作らない
    [[noreturn]] void rethrow() const
    {
        try
        {
            throw;
        }
        catch (Error &error)
        {
            append_location(error.operation);
            throw;
        }
        catch (const std::exception &error)
        {
            std::string operation = error.what();
            append_location(operation);
            throw Error{ErrorCategory::Fatal, std::move(operation)};
        }
        catch (...)
        {
            std::string operation = "Script.unhandled_exception";
            append_location(operation);
            throw Error{ErrorCategory::Fatal, std::move(operation)};
        }
    }

    /// @brief 回収用 Scope より先に作り、最後の回収と再利用ページの返却を含めた区間を閉じる
    template <typename Read> class Collection final
    {
      public:
        /// @brief 領域の確保量は当該 Script 自身の Heap からのみ取得する
        Collection(ScriptCallFrame &a_frame, Read a_read, std::string_view a_zone) noexcept
            : m_frame(a_frame), m_read(a_read), m_name(a_zone)
        {
            if (m_frame.m_api)
            {
                m_initial = m_read().first;
            }
        }

        Collection(const Collection &) = delete;
        Collection &operator=(const Collection &) = delete;

        /// @brief CPU の値は新たに確保したバイト数、GC の値は回収したオブジェクト数
        ~Collection() noexcept
        {
            if (m_frame.m_api)
            {
                const auto [allocated, live] = m_read();
                m_frame.m_cpu.value += allocated - m_initial;
                if (m_gc.active)
                {
                    m_gc.value = m_before - live;
                    m_frame.m_api->script_profile(m_frame.m_api->context, &m_gc, 0);
                }
            }
        }

        /// @brief 実体の回収直前に区間を開始する。通常 return と例外送出の双方で呼ぶ
        class Begin final
        {
          public:
            /// @brief 対応する Collection はこのガードより後で破棄される
            explicit Begin(Collection &a_owner) noexcept : m_owner(a_owner)
            {
            }
            Begin(const Begin &) = delete;
            Begin &operator=(const Begin &) = delete;

            /// @brief ManagedCallbackHeap の Scope を破棄する直前に実行する
            ~Begin() noexcept
            {
                m_owner.begin();
            }

          private:
            Collection &m_owner;
        };

        /// @brief 回収 Scope の宣言後にこのガードを保持する
        [[nodiscard]] Begin before_collection() noexcept
        {
            return Begin(*this);
        }

      private:
        /// @brief 収集中に開始元と同じ接続であることを確認してから送る
        void begin() noexcept
        {
            if (m_frame.m_api)
            {
                m_before = m_read().second;
                m_gc = {m_frame.m_cpu.instance, borrow(m_name), borrow(m_frame.m_path), m_frame.m_cpu.line};
                m_frame.m_api->script_profile(m_frame.m_api->context, &m_gc, 1);
            }
        }

        ScriptCallFrame &m_frame;
        Read m_read;
        std::string_view m_name;
        CueScriptProfileZone m_gc{};
        std::uint64_t m_initial = 0;
        std::uint64_t m_before = 0;
    };

    /// @brief 計測を有効にした場合だけ現在の確保と生存を合算する
    template <typename... Heaps> [[nodiscard]] auto track(std::string_view a_zone, const Heaps &...a_heaps)
    {
        auto read = [&a_heaps...]() noexcept
        {
            return std::pair{(a_heaps.total_allocated_bytes() + ...), (a_heaps.count() + ...)};
        };
        return Collection<decltype(read)>(*this, read, a_zone);
    }

  private:
    /// @brief 生成されたソースの定数を同期呼び出し中だけ借用する
    [[nodiscard]] static CueScriptString borrow(std::string_view a_text) noexcept
    {
        return {a_text.data(), static_cast<std::uint32_t>(a_text.size())};
    }

    /// @brief 互換 ABI の固定長診断に入るよう、ソースの短い名前を先頭のフレームから掲載する
    void append_location(std::string &a_operation) const
    {
        a_operation += "\n  at ";
        a_operation += m_name;
        a_operation += " ";
        a_operation += m_path.substr(m_path.find_last_of("/\\") + 1);
        a_operation += "(" + std::to_string(m_line) + ")";
    }

    const CueScriptEngineApi *m_api = nullptr;
    std::string_view m_name;
    std::string_view m_path;
    std::uint32_t m_line;
    CueScriptProfileZone m_cpu{};
};
} // namespace cue
