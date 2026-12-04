# ECS Component と C++ Behaviour の組み合わせ

512 体の Entity に移動・回転・拡縮の Component を組み合わせます。各 System は `TransformComponent` と自身の Component が付いた Entity だけを更新します。32 体には既存の C++ Script API を使う `HeightFromMotion` を割り当て、同じ Tick で更新された X 座標・Scale と Behaviour 自身の経過時間から高さを求めます。

`PreUpdate` で移動 → 回転 → 拡縮を実行し、`Update` で `ScriptSystem` が Behaviour を呼びます。移動が回転より先なので、その Tick の開始時の姿勢を使います。Tick の間に、ある Entity から移動と拡縮を外し、別の Entity に追加します。前者は回転と Behaviour を継続します。

リポジトリルートで `pwsh -NoProfile -File scripts/codex_build.ps1` を実行してから、次のコマンドで全 Entity の結果を確認できます。

```powershell
ctest --preset windows-vs2026-debug --output-on-failure -R '^Cue\.Sample\.EcsComposition$'
```
