# M26 実行中の Effect の差し替えと通知

対象は #294。EffectComponent を持つ Object の Script に `[Property("burst", "After effect")] private EffectRef burst;` を置き、Inspector で `.cuefx` を割り当てる。操作例は [EffectProbe.cs](../../Engine/Source/CueRuntime/Compiler/Tests/EffectProbe.cs) を参照する。

1. `ReplaceEffect(burst)` は同じ Object の前の未完了要求を取り消し、読み込みを予約する。準備中も現在の再生を続ける。
2. ResourceManager が子 Effect、Texture、Model、Material を解決する。描画資源の公開先が使用中なら後続の Tick で再試行する。公開に成功した時点で経過時間と個別の上書きを初期化し、新しい定義を再生する。
3. `CancelEffectChange()` は待機中の差し替えを取り消す。現行の再生を止める操作は `StopEffect()`。再生中の一時停止と再開は `PauseEffect()` と `ResumeEffect()`。

## OnEffectEvent

同じ Entity の有効な Script へ発生順で通知する。再生処理から Script に再入せず、更新と列挙を終えてから配送する。

| EffectEvent | 条件 |
| --- | --- |
| Completed | 親子の開始遅延、放出時間、粒子の残存時間を含む終端に到達。Loop は自然終了しない |
| Stopped | 再生中に明示停止。停止済みの再停止では通知しない |
| Restarted | 再生中に PlayEffect で先頭へ戻した |
| Replaced | 新しい定義の公開に成功した。旧再生の Completed は発行しない |
| Cancelled | 差し替え要求を取り消した。再生の終了ではない |
| Failed | 依存の取得や公開に失敗した。既存定義は維持する |
| SceneDestroyed | 生存中の再生を所属 Scene の破棄または通常の Session 停止で終了する |

生成済みの Module は ABI 26 の末尾に追加した通知入口を使う。旧 ABI の Module には新しい通知を送らない。通知は有効な Script だけが受け取り、Entity 解放後の参照を使って呼び戻さない。GPU 上の衝突時刻は CPU へ読み戻さず、衝突起点の子は親の寿命末尾に生まれる場合の最長時間を採用する。画面上の最後の粒子が消える時刻より遅い場合がある。

## 試験の見方

- `Cue.GameRuntime.SceneStreaming` は動的 Prefab で Cancelled → Replaced → Failed → Stopped → Replaced → Completed を検査する。Loop を複数周期進め、停止の重複と、死亡起点の子を含む 0.55 秒の終端を 16 ms 刻みで調べる。追加 Scene の Loop は再読込前後を含め 3 回の実体ごとに破棄通知を検査する。
- `Cue.Script.Multiscene` は制作ファイルから別プロセスに渡った差し替えと自然完了を、Script が更新した位置の値で確認する。
- 製品 App では差し替え先も AssetPack に含める。配布後の参照切れは元の Effect の再生維持と Failed を確認する。上の単体試験は実行ファイルを配布しての表示確認を含まない。

## 検証結果

2026-12-27 の Windows x64 Debug で、終了通知から姿勢を書き換えた場合に未同期の Transform が描画へ渡る問題を修正した。World の更新後、通知があった Tick だけ Owner Thread で行列を再同期する。Component 走査中・構造変更中の同期は禁止する。`Cue.GameRuntime.SceneStreaming` と `Cue.Script.Multiscene` で差し替えと終了通知を確認した。

次のコマンドで C# の使用例を C++ に変換し、出力の MSVC 構文検査も通過した。

```powershell
pwsh -NoProfile -File Engine/Source/CueRuntime/Compiler/Compile.ps1 -Source Engine/Source/CueRuntime/Compiler/Tests/EffectProbe.cs -Output out/CueRuntimeCompiler/EffectProbe.cpp -TypeId test.EffectProbe -Registration EffectProbe
```
