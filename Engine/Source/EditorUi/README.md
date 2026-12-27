# EditorUi の入力境界

EditorUi は SceneDocument を直接変更せず、所有値の EditorAction を UI 構築後の適用先へ渡す。
Transform の数値入力は `ImGuiItemFlags_LiveEditOnInputScalar` により Enter 前から有効な値を Preview する。

Escape の観測だけは Private の `TransformInspectorPanel.cpp` と `EditorUi.cpp` で `imgui_internal.h` の
`IsKeyPressed(key, flags, owner_id)` を利用する。現在の依存先は Dear ImGui 1.92.9b。
公開版の `IsKeyPressed` は InputText の所有権で遮断され、`Shortcut` で優先権を奪うと
InputText 自身の Escape 復元を妨げるため、公開 `GetItemID()` が返す実 Scalar の ID を使って
所有権を変更せずに観測する。Escape の観測では内部の文字列 Buffer を変更しない。
選択 / Play Session / Authoring と Play の切替時は、旧 Scalar の Active ID が一致するときだけ
`ClearActiveID` で入力の所有権を破棄し、別の Object や Session に入力を持ち越さない。
未保存確認 Modal は初回表示 Frame の取消も受け取るため、所有者を限定しない観測を使う。
Modal 内に Text 入力は置かず、他の入力欄の内容をこの観測で書き換えない。

Cancel Frame にも Scalar を描画して ImGui 内部の復元・Deactivate を完了させる。
その Frame の外部 Begin / Preview / Commit は抑止し、Cancel を一件だけ返す。
ImGui 更新時には、この内部 Overload・Group の Active Item ID の転送と、
`Cue.Editor.Ui` の数値入力中 Preview / Escape 復元 / 非有限入力の回帰テストを確認する。

Script の型情報は別 Process が返した所有 Metadata を draw 中だけ借用する。
EditorUi は Game DLL を読み込まず、Script の追加・削除・有効化・Property 編集を所有 Action にする。
数値 Property は Enter で確定し、Boolean は切替時に確定する。未解決型と Schema 不一致の設定は保持する。

Camera の Inspector は垂直画角を度で入力し、Enter で確定するときにラジアンへ変換する。
Near Clip と Far Clip は Scene と同じ距離単位を使う。垂直画角は 0 度より大きく 180 度未満、
距離は `0 < Near < Far` を満たす必要がある。無効な変更は Scene の検証で拒否し、Undo 履歴を維持する。
Play 中の Camera 欄は開始時の設定を読み取り専用で表示する。Script で変更した投影は Game View に反映される。

Play 中は通常の Scene 編集を抑止し、Script Property と Transform を子 Process への変更要求にする。
Transform は子 World の最新 Snapshot から表示し、入力中だけ再同期を抑止する。
Escape は入力開始値を子 Process へ要求し、Authoring の Begin / Preview / Commit は発行しない。
表示には Play 用の所有 Snapshot と受理された応答を用い、SceneDocument の保存値・Undo を変更しない。
Widget ID は Authoring / Play と Session ID で分離し、子の終了・再起動時に未確定の入力を持ち越さない。

Scene View と Game View は同じ Scene の描画値を共有し、Play 中は両方とも別 Process の実行結果を用いる。
Scene View は編集用 Camera を使い、Game View は Scene / Play の Camera を使う。
同じ Dock にある非選択 Tab は画像の描画を要求しない。別々に Dock すれば同時に表示できる。
Scene View にポインターがある間、右 Mouse Drag で見回し、中 Mouse Drag で平行移動、Wheel で前後移動する。
Play 中のゲーム入力は、Game View の画像にポインターがあり Panel に Focus がある間だけ送る。
