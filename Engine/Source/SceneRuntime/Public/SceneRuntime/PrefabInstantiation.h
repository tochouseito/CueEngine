#pragma once

#include <functional>
#include <span>
#include <string_view>

#include <Foundation/Result.h>
#include <Math/Transform.h>
#include <Runtime/WorldHandle.h>

namespace cue
{
class Prefab;
class World;

/// @brief Prefab 内の永続 Object ID を指定し、この生成だけで使用する Local Transform を渡す
struct PrefabTransformOverride final
{
    std::string_view objectId;
    math::floatTransform local;
};

/// @brief 事前に読んだ Prefab を独立した Instance として生成する。World の Owner Thread 専用
/// 同じ Object ID は別 Instance へ分離される。PrefabParentComponent は新しい Instance 内だけを指す
/// 引数は呼出中だけ借用する。上書きが無効なら World を変更せず、途中失敗では部分 Instance を回収する
[[nodiscard]] Result<SceneInstanceHandle> instantiate_prefab(const Prefab &a_prefab, World &a_world,
    std::span<const PrefabTransformOverride> a_overrides = {});

/// @brief World の確定境界で Prefab を生成する。予約前に上書きを検証し、必要な定義をすべて所有する
/// Owner Thread 専用。成功時は確定中に a_onCreated を呼ぶ。Transform の同期はその確定処理の末尾で行う
/// 既存の World::defer と同じく、確定前に Tick が失敗・停止した場合は Callback を実行せず予約を解放する
[[nodiscard]] Result<void> defer_prefab(const Prefab &a_prefab, World &a_world,
    std::span<const PrefabTransformOverride> a_overrides = {},
    std::function<void(SceneInstanceHandle)> a_onCreated = {});
} // namespace cue
