# ADR-0016: C++ Script と別プロセス Play

## 決定

- ゲーム側の継承入口は `Behaviour` とし、World 全体の実行処理は既存 `WorldSystem` の派生 `ScriptSystem` に集約する
- `GameObject` は世代付き Entity Handle と Callback 中だけ借りる API の窓口。Transform / Component の実データは World の ECS が所有する
- ゲーム開発用 DLL と製品用 Static Library は同じ Source / 型登録を使う。C++ Virtual Interface、STL、Result、Allocator の所有権は DLL 境界を越えない
- Module 境界は `Script/Abi.h` の Version 付き C ABI。固定幅の値、上限付き借用文字列、固定長 Status、Opaque Instance Token を使う
- Module は自分の Instance を生成・破棄し、ScriptSystem はその Token と DLL の寿命を所有する
- ABI Version / Table Size / Pointer Size / Build Configuration / Metadata を検査してから利用する
- SDK / 公開データ / Runtime の公開契約へ Win32 / DX12 / ImGui 型を含めない。DLL Load と Process / Pipe の具体実装だけを Windows に閉じる

## ゲーム側の登録入口

Editor の `Edit > New Script...` が `Source/<Name>.h` と `Source/<Name>.cpp` を作り、v2 の対応表を更新する。
Header にクラス定義、cpp に処理の実装と `Script/ModuleEntry.h` の `CUE_DEFINE_SCRIPT(...)` を置く。
cpp 単体で定義した Script も、同じ対応表からビルドできる。
ゲーム側の手書き `Game.cpp` は不要とし、CMake が一つの接続入口を Binary Tree へ自動生成する。

```cpp
CUE_DEFINE_SCRIPT(RotateCube,
    cue::make_script_registration<game::RotateCube>({"game.RotateCube", "Rotate Cube", 1, {}}))
```

型 ID / 表示名 / Schema Version / Property は各登録で明示する。
`cue_add_game_scripts(target)` は v2 の `ScriptSources.cueide` に載る Source と登録 Symbol を検証する。
生成入口が各登録関数を明示参照するため、Static Link でも登録が除去されない。
自動生成される `CUE_DEFINE_SCRIPT_MODULE(...)` は `CueScriptGetModule`、Module の寿命と例外境界を共通化する。
生成済みの Result 失敗は保持し、登録式が例外を投げた場合は次回呼出で初期化を再試行する。
既存の手書きの入口も利用できるが、同じ Module へ二つの入口を定義しない。
旧 v1 の対応表と手書き `cue_add_game_module` は利用を継続できる。新規作成機能は v2 への移行を要求する。
Source 作成は排他取得後に CreateNew し、登録表を最後に原子的に公開する。失敗時は未変更の新規 Source だけを回収する。
登録式は初回呼出中に評価するため、他 cpp の可変 Global 初期化順序や自動収集に依存させない。
Source 登録だけの変更では型 ID、所有権、Instance の破棄手順を維持する。

## 所有と Lifecycle

1. 検証済み Scene を実行 World に実体化し、ScriptComponent を追加する
2. World に ScriptSystem を登録する。全割当の型・Schema・Property を検証する
3. Module の Factory が既定値を適用して Instance を生成し、保存設定で上書きする
4. 初めて有効になったとき start を一度呼び、以後有効な間だけ update を呼ぶ
5. Entity / Script の削除、Play 終了、失敗時には開始済み Instance の stop を一度呼ぶ。部分 start の回収も stop の責務
6. 全 Token の destroy を試みてから DLL を解放する

非 Active な Entity / Component / Script も型検証する。無効化は更新を止めるだけで start を繰り返さない。
ScriptComponent の削除 / Entity 削除は次の更新で照合するため、stop の GameObject は既に無効な場合がある。
後始末は保存した所有資源を回収し、World 操作が必要なら先に is_alive を確認する。
Native Code の例外は ABI 内で Status に変換する。Setter / Lifecycle の失敗後は実行を継続しない。
ABI 28 以降は数値の範囲外入力を Setter の前に拒否し、`CUE_SCRIPT_PROPERTY_RANGE_REJECTED` を返す。
このとき Play 中の Inspector は以前の値を保持し、同じ Instance に再入力できる。旧 ABI と実行後の失敗には適用しない。
destroy が失敗した DLL は Unload せず、失敗した Play プロセスの終了で OS に回収させる。
SDK の利用者は Callback 内の GameObject / Engine API の参照や Component 借用を保存しない。
診断は ScriptSystem に Host が注入する Callback へ同期配送する。Runtime 自身は File 出力先や Native Logger を所有しない。
ABI 28 の `report_instance` は同期呼出やイベント購読中の Instance Token を Host で照合し、実行中の型 ID と Instance ID を記録する。
旧 DLL は当時の Table サイズと `report` を使い、Host が直接呼び出した Script に帰属する。
Setter の成功は要求された設定値を受理したことを表す。ゲーム内部の可変状態を自動で読み戻す Reflection ではない。

## Component と Script 間の通信

- `GameObject::get_component<T>()` は `math::floatTransform`、`ScriptCamera`、`ScriptMeshRenderer` の所有値を返す。`set_transform()` は Transform を World へ反映する。Camera と Mesh Renderer の公開値は読み取り専用とする。
- `find_by_name(name)` は呼出元と同じ Scene Instance を検索する。型付き `with_script<T>()` は起動済みで有効な割当を解決して同期実行する。同じ型の割当が複数ある場合は `instanceId` を指定する。参照を Callback の外に保持しない。
- `with_script<T>()` の型は `make_script_registration<T>()` で一つの型 ID に登録する。Script の `start` 順序へ依存する接続は、最初の `update` で行う。対象を操作する Callback は、必要なら第 2 引数で対象の `GameObject&` を受け取る。
- `ScriptEvent<T...>` は同じ Game Module 内で有効な購読者へ同期通知する。同じ Tick で既に無効化・破棄予約された Entity への配送を止め、再有効化後に再開する。購読者の停止・失敗または発行者の破棄で購読を解除する。Callback に `GameObject` の借用を保持しない。
- Script の開始と更新の入口は、引数なしの `void start()` / `void update()` に統一する。自分の Entity は `self()` で現在の Callback 中だけ借用し、Component と Transform は `get_component<T>()` と `transform` を使える。同期呼出とイベントは、対象の Entity と呼出元の更新時間・更新番号を呼出中だけ設定する。
- `start` / `update` の正常復帰後に暗黙 Transform 操作の失敗を回収し、C++ 例外は Module 内で捕捉して従来どおり ABI の Status へ変換する。明示的な API の `Result` 失敗は利用側で判定し、継続不能なら `Error` を投げて現在の Callback を中断する。`stop` と Property Setter の戻り値は `Result<void>` を維持する。自動 Rollback や Script 単位の継続方針は追加しない。
- C ABI の Lifecycle 関数は引き続き Status を返し、既存の Game DLL の呼出契約は変更しない。新 SDK へ移行するゲームコードは宣言と実装を更新し、静的 Library を含めて再ビルドする。
- `delta_time()` は `std::chrono::nanoseconds`、`delta_time_seconds()` は秒単位の `float`、`update_tick()` は現在の World の更新番号を返す。時間・更新番号を持たない Callback ではゼロを返す。
- `transform.position.x += value` は現在の値を一回の ABI 呼出で変更する。演算子の失敗は Callback の終了時に報告し、先に成功した変更を保持する。`translate(x, y = 0, z = 0)`、`translate(float3)`、`transform.set()` は一回の操作の変更を全て検証してから書き込む。
- Script ABI v3 で Transform の変更を追加する。Runtime は Preview 7 の v2 Module の明示的な Version 拒否を受けた場合に v2 で読み込む。新しい API を利用する Game Module は v3 SDK でビルドする。Scene の割当 ID とファイル形式は引き継ぐ。

## データと保存

- ScriptData は Runtime / Editor / SDK から独立した所有値を提供する
- 型の安定 ID、割当 UUID、Schema Version、有効状態、Property ID と型付き値を保存する
- 初期の Property は Number（有限 double）と Boolean。文字列、配列、Object / Asset 参照は後続の Schema 拡張
- `.cuescene` v1 は読み互換を維持する。Script を含む Scene は v2 に昇格し、未知 Script も設定を失わず保持する
- 型未解決、Schema 不一致、未知 Property は Play 初期化で拒否する。黙った型変換や値破棄を行わない
- Editor の割当・削除・設定変更は一回の Undo Command として正本へ確定する

## Editor と Play

- Editor は Game DLL を Load しない。専用 CuePlayHost プロセスで型情報を取得し、所有データだけを IPC で受け取る
- Play 開始時、未保存の Scene も Snapshot として IPC で子へ渡す。起動のために Scene を自動保存しない
- Editor の Preview World と子の実行 World は独立する。ゲーム実行が Preview World の状態や SceneDocument を書き換えない
- 初期 CuePlayHost は Main / Update を一つの World Owner に固定する。将来 Worker 化するときは、その Thread で World の生成・初期化・更新・停止・破棄を行う
- 描画は確定した World から所有 Render Snapshot を抽出して既存 SceneRenderer へ渡す
- Play 中の Inspector は Script Property 変更要求を Session / Request ID 付きで送る。子の更新前境界で適用し、受理応答後に Play 用表示値だけを更新する
- 通常編集は Play 中に抑止する。Play の変更を Authoring Scene へ自動で戻さない
- Process 終了 / Crash / 通信失敗を親が検出する。無応答時の Stop は期限後に所有 Job ごと回収する
- 通信の Version / Session / 長さ / 件数を検証し、Main の poll を非待機にする
- Inspector の入力 Widget は Authoring / Play / Session ごとに分離し、終了・Crash をまたいで未確定入力を編集正本へ持ち越さない
- 通信と別プロセス化は障害の分離であり、信頼できない Code を安全に実行するための Sandbox ではない

## 初期 Sample と後続

`Samples/RotateCube/Source/RotateCube.cpp` は `sample.RotateCube` を登録する。
`speed` は毎秒の回転角度、`isRotating` は更新の ON / OFF。数学計算は Math Module を使う。
CueEditorHost の Sample 起動では実行 File 隣の CuePlayHost.exe / RotateCubeGame.dll を明示する。
他 Project への Module の自動適用はしない。Library 利用時は EditorHostConfig に両 Path を指定できる。
Project ごとの Build / Artifact 選択 UI は別段階で整備する。

初期再読み込みは Stop → Build → Play。状態を保持した Hot Reload、Play の埋込み表示、一般の World State 同期、
任意 Component の ABI 登録、独立アプリの Package / Build UI はこの基盤だけで完成したものと扱わない。

Editor SceneView への埋込み表示と実行 Transform の同期は、後続の
[ADR-0031](0031-editor-embedded-play.md)で定義する。Game DLL の Process 分離と編集正本の保全は維持する。
