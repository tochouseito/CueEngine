#include <Foundation/StringId.h>

#include <string>
#include <string_view>

/// @brief UTF-8 Name の同一性、所有期間、衝突時の旧登録保持を検証する
int main()
{
    cue::StringIdTable names;
    std::string name = "光源";
    auto id = names.intern(name);
    name = "camera";
    auto again = names.intern("光源");
    auto other = names.intern("Camera");
    auto reference = cue::make_string_id("hello");
    if (!id.has_value() || !again.has_value() || !other.has_value() || !reference.has_value() ||
        reference.try_value()->value != 0xa430d84680aabd0bull || *id.try_value() != *again.try_value() ||
        *other.try_value() == *id.try_value())
    {
        return 1;
    }
    // 同じ ID と別の元名を意図的に渡し、ハッシュだけで一致しないことを確認する
    auto collision = names.verify(*id.try_value(), "Camera");
    if (collision.has_value() || collision.try_error()->operation != "StringId.collision" ||
        !names.verify(*id.try_value(), "光源").has_value() || names.verify(*reference.try_value(), "hello").has_value())
    {
        return 2;
    }
    if (names.intern("").has_value() || names.intern(std::string_view{"A\0B", 3}).has_value() ||
        names.intern("\xc0\x80").has_value() || names.intern("\xed\xa0\x80").has_value())
    {
        return 3;
    }
    return 0;
}
