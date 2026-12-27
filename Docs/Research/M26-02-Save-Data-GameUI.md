# M26-02　セーブ・ゲームデータ管理・ゲームUIの統合状況

[Issue #276](https://github.com/tochouseito/CueEngine/issues/276) の第1〜3分野。対象は `b7bd03c` に [#275のローカル変更](M26-01-Module-Boundaries.md)を加えた Windows x64 環境。現行の Native C++ を使用した。機能の有無と、ゲーム制作者が同じ手順で Play と製品 App に反映できるかを分けて調べた。

## 結論

- **セーブ**　保存基盤は動作するが、標準のゲーム Script から呼び出す接続がない。Dungeon の「続きから」はゲーム側の独自実装。
- **データ表**　明示的な再取り込み後は Play と製品 App で攻撃力15が一致した。CSV を変更し、再取り込みを省いた場合は **Play で15、製品 App で17** になった。
- **ゲームUI**　Scene に保存する UI と毎 Tick に Script が作る UI がある。両方式で左クリックを試すと、Script で生成したボタンを押した場合だけゲーム側にも左押下が届いた。

## 対応表

**実測** は今回実行したテスト・追加検証で確認した範囲、**実装** はソースで確認した範囲。**未接続** は既存の実装に到達する標準経路が見当たらないもの、**未対応** は該当機能自体が見当たらないもの。**未検証** は挙動を断定しない。**対象外** はその機能に要求しない工程。詳細と根拠は各節に記載した。

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| S1 進行セーブ | 実測・番号別のスロット | テスト用保存先の設定・一覧なし | 未接続 | 実測・別プロセスで復元 | 未接続 | 未接続 | 同梱なし。Dungeon は別実装 |
| D1 アイテム・敵 | 実測・CSV 検証 | 実装・Assets の右クリック、型別の参照欄 | 実測・`open_table`、`get` | 実測・ID とデータを保持 | 実測・取り込み済みの値 | 実測・Cook 済みの値 | 一時テスト、外部の Dungeon |
| D2 名前・言語 | 実測・日英 | 実装・名前表の指定とプレビュー | 実測・`GameLocalization` | 実測・日英を保持 | 実測・切替と代替文字列 | 実測・同じ条件 | 一時テスト、外部の RotateCubeTest |
| D3 任意の列・スキル表など | 汎用定義は未対応 | 定義作成なし | 独自の行型は未対応 | 独自形式は未対応 | 標準経路なし | 標準経路なし | 同梱なし |
| U1 Scene 配置型 | 実装・7種類 | 実装・Game UI コンポーネント | 実測・Bar の値の読み書き。文言・画像の差し替えは未対応 | 実測・初期値とレイアウト | 実測・描画データに反映 | 実測・Bar が50% | テストあり、常設の同梱例なし |
| U2 Script 即時型 | 実装・3種類 | Script を割り当てる。要素単体の配置は対象外 | 実測・Label、Button、Bar | 個々の要素は対象外。毎 Tick 再生成 | 実測・Label と Bar を転送 | 実測・Bar が75%、Label の描画 | 外部の Dungeon にタイトル・設定画面 |
| U3 UI とゲーム入力 | 実測・ボタンの入力消費に差 | 実装・Game View で入力 | 実測・同一 Tick の左押下 | 入力状態は対象外 | 実装・画像の表示範囲で正規化 | 実装・アプリ内の表示領域で正規化 | 両画面での実クリック比較は未検証 |

「同梱」はこのリポジトリの `Samples` と `Templates` を対象とした。テストが一時生成するゲームと別リポジトリの制作例は区別した。Script から独自にファイルを扱えることは、標準のセーブ API には数えていない。

## S1　セーブ

[SaveSlots](../../Engine/Source/GameRuntime/Public/GameRuntime/SaveSlots.h#L15) は一覧・読み込み・保存・削除を提供する。Windows の既定は `%LOCALAPPDATA%\CueSaves\<projectId>\<番号>.cuesave`。既定の上限は1スロット64 MiB。Project ID ごとに分け、同じディレクトリ内で置換する。保存内容はバイト列で、何を保存し、古い版をどう読むかはゲーム側の責務。[保存処理](../../Engine/Source/GameRuntime/Private/SaveSlots.cpp#L41)・[Windows の保存先](../../Engine/Source/Platform/Windows/Private/WindowsFileSystem.cpp#L314)

| 確認箇所 | 判定と根拠 |
|---|---|
| 保存 → 再起動 → 読み込み | [SaveSlotsTests](../../Engine/Tests/GameRuntime/SaveSlotsTests.cpp#L23) で独立した一時領域に書き、子プロセスで復元した。容量超過・置換失敗時の旧データ保持、一覧、別 Project の隔離、削除も通過。実際のゲームを起動したセーブ試験ではない。 |
| ゲームからの呼び出し | `Engine/Source` で `SaveSlots` の利用を検索すると定義とビルド指定のみ。[Script ABI](../../Engine/Source/Script/Public/Script/Abi.h#L353) にスロット操作がなく、[PlayHost](../../Engine/Source/PlayHost/Main.cpp#L445) と [製品Host](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L225) から [GameSession](../../Engine/Source/GameRuntime/Public/GameRuntime/GameSession.h#L99) に保存サービスを渡す経路もない。Scene 保存や Script プロパティの永続化とは別の用途。 |
| 保存先の指定 | 製品側には [GameStartupConfig の projectId](../../Engine/Source/GameRuntime/Public/GameRuntime/GameStartup.h#L23) がある。[PlayHost の起動情報](../../Engine/Source/PlayHost/Main.cpp#L41) には保存用の Project ID を渡す明示的な項目がない。 |
| 外部の制作例 | ローカルの `Dungeon/Assets/Source/DungeonStorage.cpp` の `read_campaign_checkpoint` と `write_campaign_checkpoint` を確認。通常は Play・製品とも `%LOCALAPPDATA%\Dungeon\campaign.txt` を使用し、音量は `audio.txt`。展示モードは保存先を分離する。独自のファイル置換、旧版読込、内容の検証を持つ。既存のユーザーデータの読み書きは行っていない。 |

**次の確認手順**　標準 API を接続した後に、テスト用の保存先で所持金・アイテム ID を保存し、Play 停止・再開と App 再起動をそれぞれ試す。初期状態では Play から製品の進行を上書きできないようにし、同じセーブを使う試験だけ明示的に共有する案を推奨する。

## D1〜D3　ゲームデータ管理

[CSV 読み込み](../../Engine/Source/Assets/Private/DataTable.cpp#L213) は UTF-8 と次の3形式に対応する。列の順序は変更できる。

| 表 | 列 | Script の行型 |
|---|---|---|
| アイテム | `id, name_key, attack, price` | `ItemRow` |
| 敵 | `id, name_key, hp, attack, attack_interval_ms` | `EnemyRow` |
| 名前 | `key, ja`、任意で `en`（列を付ける場合は全行必須） | `ItemNameRow` |

元の CSV は1表あたり [4 MiB](../../Engine/Source/Assets/Public/Assets/DataTable.h#L17)・[65,536行](../../Engine/Source/Assets/Private/DataTable.cpp#L21) まで。全表の Cook 済みデータ合計は [64 MiB](../../Engine/Source/Assets/Private/DataTable.cpp#L25)。価格や攻撃力は表の列として利用できる。武器固有の射程やスキルの消費量などを独自の列として足す標準機能はない。

### 制作手順とデータの流れ

1. 名前 CSV を先に [Assets の右クリックメニュー](../../Engine/Source/EditorUi/Private/AssetBrowser.cpp#L425) から取り込む。アイテム表・敵表では参照する名前表を指定し、[プレビュー](../../Engine/Source/EditorUi/Private/AssetBrowser.cpp#L692) で確認する。取り込みが成功すると ID・ソース名・名前表 ID と値を [`.cuetable`](../../Engine/Source/Assets/Private/DataTable.cpp#L695) に保存する。
2. Script に `TableRef<ItemRow>`、`TableRef<EnemyRow>`、`TableRef<ItemNameRow>` を公開し、[Inspector](../../Engine/Source/EditorUi/Private/ScriptInspectorPanel.cpp#L103) で割り当てて Scene を保存する。取り込み時の名前表による検証と、Script が開く名前表の指定は別。型が同じ別の名前表を誤って割り当てる余地がある。[参照欄の試験](../../Engine/Tests/Editor/EditorScriptUiTests.cpp#L482)
3. [`open_table`](../../Engine/Source/Script/Public/Script/Behaviour.h#L515) で参照し、[`find` と `get`](../../Engine/Source/Script/Public/Script/DataTable.h#L96) を使い分ける。該当行がない場合、前者は空、後者はエラーとなる。[`GameLocalization`](../../Engine/Source/Script/Public/Script/DataTable.h#L150) は英語列がなければ日本語、キー自体がなければ指定した代替文またはキーを返す。Editor の表示言語とは独立している。
4. [Play](../../Engine/Source/WindowsHost/Private/ProjectSceneAssets.cpp#L605) は取り込んだ値を使う。製品ビルドは [元 CSV を再読込・検証](../../Engine/Source/Assets/Private/DataTable.cpp#L714) して [AssetPack に格納](../../cmake/CookGameAssets.ps1#L539) する。製品 App の実行時は [Pack 内の表](../../Engine/Source/Assets/Private/AssetPack.cpp#L1532) を使う。共通の [ResourceManager](../../Engine/Source/Assets/Private/ResourceManager.cpp#L186) は起動時に表をまとめて保持する。実行中に CSV を書き換えても反映されない。

### 再取り込みと Cook の比較

[標準の統合試験](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.cpp#L608) では、攻撃力・HP を更新した後、明示的に2表を再取り込みする。別の [AssetBrowser 試験](../../Engine/Tests/EditorHost/EditorAssetBrowserTests.cpp#L243) は、CSV だけを編集した場合に Cook と取り込み済みの値が異なることも検査している。以下はこの2条件を、実際のゲームで比較した結果。

| 元 CSV の攻撃力／敵 HP | 取り込み操作 | Play | Release 製品 App |
|---|---|---|---|
| 12／32 | 初回取り込み | 12／32 | この段階では未作成 |
| 15／35 | 2表を再取り込み | 15／35、Debug Play でも一致 | 15／35 |
| 17／37 | 元 CSV のみ変更し、再取り込みせず Play と製品ビルドを実行 | **15／35** | **17／37** |

1. Native C++ の RotateCube を作成し [テスト用 Script](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.ps1#L54) で `iron_sword` と `slime` を読む。攻撃力を100で割って Cube の X 座標に設定し、敵 HP が攻撃力 + 20 でなければ初期化に失敗する。名前と翻訳も同じ Script で検査する。
2. 15／35 の再取り込みを確認して Play を停止する。元 CSV だけを17／37に書き換え、`import_table_csv` を呼ばず新しく Play する。同じプロジェクトを Editor の Build から Windows x64 Release でビルドし、[配布先を変えた App でも初回と最終フレームの X を比較](../../Engine/Tests/GameRuntime/GameAppProcessTests.cpp#L261)する。
3. 観測したのは EditorHost の API を経由した手順。OS のフォーカス移動や外部変更通知をすべての条件で試したわけではない。

一時コピーに対する `CueAssetCooker cook-tables` の検証では、出力用に空のディレクトリを用意した。元の3表で成功。未登録の `Skills.csv` を追加しても出力は3表のまま。未知の `name_key`、重複 ID、登録済みの敵 CSV 欠落はそれぞれ失敗し、出力はいずれも0件だった。**フォルダに CSV を置くだけでは新しい表にならない。** 一方、登録済みの表は全件が Cook の対象なので、起動 Scene で使わない表の不整合もビルドを止め得る。

**列と表示の境界**　名前表に `en` 列を残して英語名だけ空欄にすると、2行目の `invalid English name` で Cook が失敗した。日本語だけを使うなら `en` 列自体を省く。アイテム表に `range` を足して5列にすると [列数で敵表と判定](../../Engine/Source/Assets/Private/DataTable.cpp#L230) するため、`hp: missing column` と表示された。拡張しようとした表を誤解しやすい。

## U1〜U3　ゲームUI

| 観点 | Scene に配置する UI | Script が生成する UI |
|---|---|---|
| 作り方 | [Inspector の Game UI](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L1190) を追加し、種類・位置・サイズ・初期値などを編集。Canvas の子に自由・横・縦配置を指定できる。 | [`Behaviour`](../../Engine/Source/Script/Public/Script/Behaviour.h#L264) の `update()` から `ui_label`、`ui_button`、`ui_bar` を呼ぶ。次の更新でも必要なら再提出する。 |
| 種類 | Canvas、Label、Button、Bar、Checkbox、Slider、Image。Canvas 自身は描画しない。 | Label、Button、Bar。画像やスライダーを生成する同等の即時 API はない。 |
| 状態 | [Scene 形式](../../Engine/Source/Scene/Private/Scene.cpp#L842) に初期設定を保存。`ui_value()` で確認し、`set_ui_value()` で Bar、Slider、Checkbox を変更できる。Button の値は押下した Tick だけ1。実行中の変更は Scene の初期値や進行セーブに自動で戻らない。 | テキストや値をその都度渡し、ボタンはその場で戻り値を受け取る。再起動後に復元したいデータはゲーム側が保持する。 |
| 制約 | [既設 UI の Script 操作](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1609) に Label の文言や Image の参照先を差し替える公開操作は見当たらない。[Play 中は Game UI の定義を編集できない](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L1630)。 | [更新時の登録](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1738) に依存。ボタンの所有者・矩形・文言・提出位置が変わる Tick に誤って発火させない処理がある。 |

[Scene の往復試験](../../Engine/Tests/Scene/SceneRenderComponentsTests.cpp#L900) では縦配置の Canvas で Checkbox の ON、Slider の値 0.75、Image のテクスチャ ID 復元と依存関係が欠けた場合の拒否を確認した。描画を伴わない World での検査。

### 入力と表示経路

- **Play**　[Game View の画像](../../Engine/Source/EditorUi/Private/SceneViewPanel.cpp#L1077) を基準に [Editor が入力を変換](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L1415) し、別プロセスでゲームを実行する。[UI を含む描画データ](../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L1125) を返し、[Game View のみ](../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L13448) に合成する。[描画試験](../../Engine/Tests/Renderer/DX12SceneRendererTests.cpp#L5355) では Scene 側に Bar が出ず、Game 側に出ることを画素で検査した。
- **製品 App**　[ウィンドウ内の描画領域](../../Engine/Source/Platform/Windows/Private/WindowsGameInput.cpp#L259) を基準に入力する。表示設定の確認中は [ゲーム入力をリセットして確認 UI を追加](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L589) する。実行中の画像転送では [GPU 登録待ちの画像参照をそのフレームだけ外す](../../Engine/Source/WindowsHost/Private/RuntimeSceneTextures.cpp#L323)。
- **共通**　[GameSession](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L443) で合成し、[ゲーム分の上限は64要素、文字列は256バイト](../../Engine/Source/RenderData/Public/RenderData/GameUi.h#L10)。Scene 側が先に枠を確保し、残りを Script が使う。[表示枠を超えた場合は警告して末尾を省く](../../Engine/Tests/Runtime/GameSessionTests.cpp#L809)。Canvas は描画枠を使わないが [Scene 側の収集上限](../../Engine/Source/SceneRuntime/Private/GameUiLayout.cpp#L90) の件数には入る。製品の表示確認用は別の1枠。
- **見た目**　[Inspector](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L1358) は Bar にもテキスト欄を出すが、[描画処理](../../Engine/Source/Renderer/DX12/Private/DX12GameUiPass.cpp#L149) は Bar の文字を描かない。現状で数値を表示するには Label を併用する。

### 追加検証で再現した入力差

[GameSessionTests](../../Engine/Tests/Runtime/GameSessionTests.cpp#L756) を検証用に複製し、同じセッションに2種類のボタンを用意した。1 Tick 表示した後、左押下と押下位置を渡し、次の入力の前に中立状態を1 Tick 挟んだ。Script は `ui_button()` 評価後に `input()` から左ボタンの押下を読んだ。

| 押した対象と正規化座標 | ボタンの反応 | 同じ Tick に Script から見えた左押下 |
|---|---|---|
| Script Button (0.15, 0.27) | `ui_button()` が1回成功 | あり |
| Scene Button (0.65, 0.27) | Button の値が1、Hover あり | なし |

[Scene の入力判定](../../Engine/Source/SceneRuntime/Private/GameUiLayout.cpp#L231) が消費したときだけ [ゲームに渡す左ボタンを消す](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L289)。即時 UI とゲーム内攻撃で同じ左クリックを使う場合、両方が成立し得る。現在はゲーム側でメニュー中の攻撃処理を止めるか、ボタン処理後に攻撃を判定し、操作済みなら攻撃を見送る。別 Script の攻撃処理にも判定の共有が必要。これは共通の GameSession へ入力を注入した結果であり、実機マウスによる全表示モードの比較ではない。

### 表示と文字列の追加検証

1. 一時プロジェクトで Cube に Game UI の Bar を付け、位置 (0.05, 0.06)、サイズ (0.40, 0.08)、初期値 0.25 で保存・再読込した。Script の `start()` で初期値を確認してから 0.5 へ変更し、再度値を読み取った。`update()` で同じ幅の Bar を Y = 0.18 に 0.75、Label を Y = 0.30 に `HUD 276` として追加した。
2. Play と Debug Play の `play_view_snapshot()` で3要素の位置、値 0.5 と 0.75、表示文字列を確認した。UI の初期値は次回 Play でも 0.25 に戻った。実際の Editor ウィンドウを目視した結果とは区別する。
3. 同じプロジェクトの Windows Release App を `--warp --frames 40 --validation-image ... --validation-report ...` で実行し、正常終了を確認した。1280×720 の出力画像で X = 64〜575 の512画素を横に走査すると、Y = 72 で256画素、Y = 158 で384画素がバーの色 (70, 202, 167) だった。50% と 75% に一致し、Label の矩形にも明るい文字の画素を確認した。文字列自体の一致は Play の描画データで検査した。
4. 名前表の日本語名を「剣」100文字（UTF-8 で300バイト）に変更すると Cook は成功した。別途、同じ文字列を共通の GameSession 内で [`submit_game_ui`](../../Engine/Source/Script/Private/GameObject.cpp#L71) の Label に渡すと [`Script.game_ui.kind_or_text_size`](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1745) で拒否された。ASCII 256バイトは受理、257バイトは拒否。名前表の [上限は1,024バイト](../../Engine/Source/Assets/Private/DataTable.cpp#L23) であり、翻訳できてもそのまま UI に渡せるとは限らない。これは API への提出試験で、文字が画面の幅に収まるかは別途確認が必要。

## 対応の優先順位

以下は調査結果に基づく提案で、今回の変更には含めない。

| 順 | 区分・担当 | 対応案 | 完了を判断するテスト |
|---|---|---|---|
| 1 | 既存経路の統合・Assets／EditorHost／Cooker | Play 開始前と製品ビルド前に登録表の内容と元 CSV の差を同じ検証処理で確認する。差があれば対象表と再取り込み操作を示し、未反映のまま別の内容で配布されるのを防ぐ。失敗時は直近の正常な取り込み結果を保つ。 | 15→17 のケースで差を通知し、再取り込み後は両方17。壊れた CSV でも元の表と割り当てが残る。 |
| 2 | 既存経路の統合・GameSession／ScriptRuntime | UI 用の入力とゲームに渡す入力を分ける。前回表示した即時 Button と Scene の操作対象に対して、Script の実行順によらず左押下を消費する規則を共通化する。 | 両方の Button でクリック1回、攻撃0回。別 Script、重なり、Slider のドラッグ、メニュー切替、UI 外の攻撃も確認する。 |
| 3 | 未接続・PlayHost／製品Host／GameSession | Project ID と保存領域を Host が決め、既存の SaveSlots をセッションから利用可能にする。Script には番号で一覧・読込・保存・削除できる窓口を新設し、保存失敗と未保存を区別する。 | Play と製品の保存先が初期状態で分離され、それぞれで再起動後も復元できる。容量不足と置換失敗で旧データを失わない。 |
| 4 | 既存経路の整合・EditorUi／Script | Bar の無効な文字欄を整理し、画面表示用の文字列が UI 上限を超える場合の診断と表示方法を決める。CSV 読み込み時に想定した表の種類と問題の列を示す。 | 日本語と英語で上限をまたぐテキスト、誤った列、翻訳漏れを制作者が特定できる。 |
| 5 | 新規開発・UI／データ管理 | 配置済み Label と Image の実行時変更、画面上での配置・プレビュー、表と UI の紐付け、任意の列型・言語の追加を順に検討する。 | 表からアイテム名・価格を引き、Scene に置いた一覧を Script で更新する同梱サンプルを用意し、Play と製品で比較する。 |

### 重複と移行

- **セーブ**　Dungeon と SaveSlots は保存先決定・ファイル置換の役割が重なる。共通化の対象は保管処理。チェックポイントの項目、版ごとの変換と値の妥当性はゲーム側に残す。旧ファイルからの移行はバックアップを取った複製で検証し、既存データを自動上書きしない。
- **データ表**　CSV 解析と参照検証は取り込みと Cook が共用する。差は元データを読む時点にある。[旧 `read_table_row`](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L237) は `read_table_row_v2` を呼ぶ互換処理。旧 API の廃止は移行後に判断する。
- **UI**　Scene 型と即時型は使用目的が違い、描画データは既に共通。重複する入力判定と消費ルールを先に整理する。外部の `Dungeon/Assets/Source/DungeonRun.cpp`、`DungeonTitle.cpp`、`DungeonUi.cpp` と `RotateCubeTest/Source/DataTableExamples.cpp` が移行時の実例になる。
- [M26-06 #280](https://github.com/tochouseito/CueEngine/issues/280) に表の Asset ID・行型と名前表参照、UI の種類・配置・初期値・保存規則を引き継ぐ。Scene の初期値とゲームの進行データを区別する。
- [M26-07 #281](https://github.com/tochouseito/CueEngine/issues/281) に `find` と `get` の欠損時の違い、言語の代替規則、UI の入力と Tick 単位の寿命、スロットの失敗処理を引き継ぐ。移行前後で同じゲームデータを使い、停止・再起動後も比較する。
- [M26-08 #282](https://github.com/tochouseito/CueEngine/issues/282) に入力の競合、翻訳文字列と UI の長さの差、64要素の境界、画面比率変更時の表示・入力領域の比較を引き継ぐ。

## 検証範囲

Windows x64 の既存 Debug ビルドで関連 CTest **14件すべて成功**、スキップ0件、326.53秒。`Cue.RotateCube.NativeCppTables` は一時プロジェクトを作り、EditorHost 経由の編集・再読込、Play、Debug Play、Windows Release 製品 App のビルド・実行を含む。

```powershell
ctest --preset windows-vs2026-debug -j 1 --output-on-failure -R '^Cue\.(Runtime\.(SaveSlots|GameSession)|Scene\.(RenderComponents|Core|Script)|Assets\.Catalog|Editor\.(ScriptUi|AssetBrowser|Document|Ui)|Script\.(Runtime|Sdk)|Renderer\.DX12\.SceneRenderer|RotateCube\.NativeCppTables)$'
```

未取り込みの17／37、Cook の異常系、2種類のボタンの入力、文字列長、UI の同時表示と画素計測は調査用に一時コピーした試験で確認した。上の CTest だけでは追加試験は再現されない。テスト対象のプロジェクト・CSV は一時領域に限定した。

**未検証**　実機 GPU での表示、異なる画面比率・DPI での実マウス操作、追加 Scene を含む全 UI 種類の配置と入力、実ユーザーの旧セーブ移行。今回はデータの流れを確認するため、描画は WARP、入力は GameSession での再現を中心にした。Dungeon と RotateCubeTest は参照例としてコードを照合し、両プロジェクト自体のビルド・実行は行っていない。
