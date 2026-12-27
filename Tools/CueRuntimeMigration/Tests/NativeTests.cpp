#include <typeinfo>

#include <Script/ModuleEntry.h>

#include "Native/Counter.h"

/// @brief Script の登録と生成は C# 変換器が実装する
cue::ScriptRegistration CueScriptRegister_Counter();

/// @brief Inspector 参照を設定し、生成されたインスタンス同士で状態を共有しないことを検証する
int main()
{
    auto registration = CueScriptRegister_Counter();
    const auto &properties = registration.descriptor.properties;
    if (!registration.type || *registration.type != typeid(migration::Counter) || properties.size() != 6 ||
        registration.setters.size() != properties.size() ||
        properties[0].assetKind != cue::ScriptAssetKind::Audio ||
        properties[2].assetKind != cue::ScriptAssetKind::ItemsTable ||
        properties[3].assetKind != cue::ScriptAssetKind::ItemNamesTable ||
        properties[4].assetKind != cue::ScriptAssetKind::EnemiesTable)
    {
        return __LINE__;
    }
    auto first = registration.create();
    auto second = registration.create();
    auto sound = properties[0].default_value();
    sound.text = "5d048668-bf3c-43bf-8cba-41d96a1b5635";
    if (!registration.setters[0](*first, sound).has_value())
    {
        return __LINE__;
    }
    first->start();
    second->start();
    first->update();
    // 接触相手へのアクセスを行わない例。GameObjectRef の再利用や保持は行わない
    const cue::ScriptCollision collision{
        cue::GameObjectRef(cue::Result<cue::GameObject>::failure({cue::ErrorCategory::InvalidState, "test"})), true};
    first->OnCollisionEnter(collision);
    const auto *a = dynamic_cast<migration::Counter *>(first.get());
    const auto *b = dynamic_cast<migration::Counter *>(second.get());
    if (!a || !b || a->value != 3 || b->value != 1 || a->audioId != sound.text || !b->audioId.empty() ||
        a->hits != 1 || b->hits != 0)
    {
        return __LINE__;
    }
    return 0;
}
