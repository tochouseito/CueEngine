# M26-08　ゲーム UI とプレイヤー別入力

[UI エディターの課題](https://github.com/tochouseito/CueEngine/issues/282) と [入力の課題](https://github.com/tochouseito/CueEngine/issues/293) の実装範囲です。[GameUI サンプル](../../Samples/GameUI/README.md) には手動操作とスクリプトの例があります。

## UI エディター

- CueEditor の **表示 → UI エディター** から開く。Hierarchy と Inspector の選択と連動する。
- Canvas、Label、Button、Bar、Checkbox、Slider、Image を配置できる。自由配置で要素を移動し、選択中は右下をドラッグしてサイズを変更する。Esc で未確定のドラッグを取り消す。移動と拡縮はボタンを離した時に 1 履歴にまとめる。
- 親を Hierarchy で変更する。Inspector でアンカー、オフセット、サイズ、テキスト、初期値、テクスチャを指定する。縦並び、横並びでは親 Canvas が間隔と枠を決める。
- プレビューの 5 つの解像度はシーンを変更しない。実行時と同じ [配置計算](../../Engine/Source/RenderData/Public/RenderData/GameUiPlacement.h) を通す。Image は編集用の矩形と名前を表示し、テクスチャの実画素は Game View で確認する。
- Scene からは Canvas を含む 64 要素まで収集する。描画枠は Script と合わせて 64 件で、Canvas 自身は描画枠を使わない。1 要素のテキストは UTF-8 で最大 1,024 バイト。超過した要素は入力からも除外し、GameSession が警告する。文言の表示範囲は各要素の矩形に従う。

## CueRuntime からの接続

| API | 用途 |
| --- | --- |
| `UiPressed(button)` | ボタンが押された Tick を取得する。 |
| `UiValue(control)` | Slider、Bar、Checkbox などの現在値を取得する。 |
| `SetUiValue(control, value)` | Slider、Bar、Checkbox を 0〜1 の値で更新する。 |
| `SetUiText(control, text)` | Canvas と Image を除く要素の表示文言をその場で変更する。 |
| `Input.HasPointer()` と `Input.Pointer()` | ゲーム画像の左上を原点とする正規化座標を取得する。 |
| `Input.HasPointerPress()` と `Input.PointerPress()` | 左クリックが始まった時点の位置を取得する。UI が消費した押下は除外される。 |
| `Input.WasReset()` | フォーカスや入力対象の切り替えで古い状態を破棄した Tick を確認する。 |
| `Input.Rebind("Equip", 0u, GameKey.J)` | 現在の割り当ての指定スロットをキーまたはマウスボタンに変更する。 |
| `Input.SaveBindings(player)` | プロジェクト既定値と異なるアクションを保存する。 |
| `Input.LoadBindings(player)` | 指定プレイヤーの変更を既定値に適用する。未保存なら既定値、不正なファイルでは現在値を保持して false を返す。 |
| `Input.ResetBindings(player)` | そのプレイヤーのファイルだけを削除し、現在の入力を既定値に戻す。 |

入力は Session に 1 組ある。切り替えるプレイヤー番号をゲームが選び、開始時などに LoadBindings を呼ぶ。複数プレイヤーによる同時入力のルーティングは対象外。保存場所は `%LOCALAPPDATA%\CuePlaySaves\<projectId>\Player<n>.cueinput`、製品では `CueSaves`、検証専用起動では `CueValidationSaves`。進行データのスロット一覧にプレイヤー設定は含まれない。

## 検証

```powershell
ctest --test-dir out/M26Bench/Build -C Development -R '^Cue\.(Editor\.Application|Editor\.Ui|Platform\.Windows\.GameInput|Scene\.RenderComponents|Script\.Runtime|Runtime\.SaveSlots|Runtime\.GameSession|GameUi\.Session)$' --output-on-failure
pwsh -NoProfile -File Engine/Source/CueRuntime/Compiler/Tests/Verify.ps1
```

- `Cue.Editor.Application` は Canvas 配下への追加、Undo／Redo、位置変更、保存・復元を確認する。
- `Cue.Editor.Ui` は ImGui の実メニューで UI エディターを開き、ドラッグによる移動がマウス解放時だけ確定して Undo で戻ることを確認する。正方形の Game View で中央の押下座標と黒帯の除外も調べる。
- `Cue.Platform.Windows.GameInput` は Windows メッセージの変換、Play 入力の合成、押下位置とフォーカスのリセットを確認する。
- `Cue.Scene.RenderComponents` は Checkbox と Slider の配置と操作、フォーカス移動、入力の消費を確認する。
- `Cue.Script.Runtime` は現在座標と押下座標、フォーカス喪失のリセットと旧 ABI のテーブル長を確認する。
- `Cue.Runtime.SaveSlots` は 2 人の設定の分離、別プロセスでの再読込、未保存・破損時、リセットを確認する。
- `Cue.Runtime.GameSession` は文字列の上限、不正な UTF-8、即時 UI と Scene UI の重なり、表示枠超過時の警告を確認する。
- `Cue.GameUi.Session` は [Hud.cs](../../Samples/GameUI/Source/Hud.cs) を実際に C++ へ変換し、保存・再読込後の Scene で実行する。Play と製品の保存領域を切り替え、16:9、4:3、9:16 の矩形に対するクリック、スライダー、テキスト、背景への入力漏れ、キー再割り当ての復元を確認する。

Windows x64 の Development で上記 8 件がすべて成功した。CueRuntime.Compiler も正常 5 件、診断 22 件、エラー時の上書き防止を確認した。

## SDK 統合時の追加検証

追加で Windows x64 Development の製品 App を 1280×720、960×720、540×960 で起動し、ボタン操作で「装備なし」から「剣を装備中」へ変わることを実画面で確認した。Play とテスト用デバッガーでの Debug Play は同じ3比率でボタンとスライダーを別プロセスから検査した。フォーカス取得直後の入力はリセットし、次の入力から扱う。全境界の手動クリックとプレイヤー別の全組み合わせの実機試験は行っていない。
