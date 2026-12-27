# #292 CueRuntime の実行時描画変更

## 対象の選択

Inspector で `ObjectRef`、`MaterialRef`、`ModelRef` を割り当てる。対象は呼び出しの都度、同じ Scene Instance から解決する。別 Scene に固定の Entity 番号を持ち越さない。C# の例は [VisualProbe.cs](../../Engine/Tests/GameRuntime/VisualProbe.cs)。

- `SetPointLight(target, color, intensity, range)` は点光源、`SetDirectionalLight(target, color, intensity)` は平行光源。色は 0〜1 の線形 RGB、強度は 0 以上、範囲は正の距離。
- `SetSpotLight(target, color, intensity, range, inner, outer)` の角度は度で指定する。円錐の内外半角を描画側と同じ関数で検証する。どの光源でも影の設定や Transform は保持する。
- `SetLine(target, start, end, color, alpha)` の両端は Local 座標。座標は有限値、色と不透明度は 0〜1。別の種類の Component を持つ Object に適用したり範囲外の値を渡したりしても既存の値は変更せず、Script 実行境界へエラーを返す。
- `SetMaterialSlot(target, slot, material)` は 0 始まりのインデックス。適用時に Model の永続 Slot ID へ解決し、その Object 内だけ上書きする。`ClearMaterialSlot(target, slot)` でその Slot を制作時の状態に戻す。別の Slot や共有 Material は変更しない。
- `ReplaceModel(target, model)` は MeshRenderer を含む Object が対象。適用時に旧 Model の個別 Slot 要求を解除する。Model ID が変わった場合は旧モデル専用のアニメーション設定も解除する。

## 状態と寿命

`ModelStatus(target)` と `MaterialSlotStatus(target, slot)` は同じ値を返す。

|値|状態|
|---|---|
|0|要求なし、または Slot 解除済み|
|1|非同期で読込中|
|2|CPU 側のデータ取得完了|
|3|描画側の公開待ち。製品 App は GPU 転送を含む|
|4|その Object の描画 Snapshot に採用|
|5|読込、Slot の解決、または公開に失敗|
|6|適用前の要求を取消済み|

`CancelModelChange(target)` と `CancelMaterialSlotChange(target, slot)` は未適用の変更だけを取り消す。再要求も前の候補だけを破棄する。失敗、取消、Entity の破棄時に未公開の転送候補を取り下げる。同一 ID の要求は ResourceManager で共有し、他の Object が使っている資源を一括で捨てない。

Windows App は Scene 読込と同じ GPU 準備、完了確認、公開処理を行い、成功後に Component を確定する。Play と Debug Play は描画を Editor に委譲する。状態 4 は公開対象の Snapshot への反映を意味し、Editor の GPU 完了やディスプレイへの表示完了を保証しない。

## 確認方法

`Cue.GameRuntime.VisualChanges` は非同期読込を行い、描画側の準備待ち・取消・公開失敗をテスト用 Callback で再現する。Light と Line の値の拒否、2 Slot の独立更新、解除、対象の破棄後に別 Object の描画が維持されることを確認する。

[SceneLifecycle の試験](M26-Completion.md) では、起動 Scene の Cube を対象にモデル変更の取消と再要求、Slot 0 の上書きと解除を行う。Play と Debug Play で描画用 Snapshot のモデル ID と材質 ID、光源の範囲 4、Scale 0.5 を適用した線の始点 Y −0.5、破棄後の光源と線の消滅を確認した。製品 App の通常起動でも cancelled → model → painted → cleared の順で記録した。別に50、135、460フレームの画面を取得し、上書き、解除、全 Scene 破棄後の背景と正常終了を確認した。端末の物理的な切断による GPU 障害は試していない。
