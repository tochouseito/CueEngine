# M26-02　Scene・Prefab・オブジェクト管理、Component・Script API、入力・InputManager の統合状況

[Issue #276](https://github.com/tochouseito/CueEngine/issues/276) の第4〜6分野。[第1〜3分野の対応表](M26-02-Save-Data-GameUI.md)に続き、`release` の `b7bd03c` に [#275 のローカル変更](M26-01-Module-Boundaries.md)を含めた状態で確認した。対象は Windows x64、Native C++。Editor で作ったものを保存し、Play と製品 App から同じように利用できるかを調べた。

## 結論

- **Scene と Prefab**　同じ Scene の複数ロード、インスタンスごとの検索、通常の Prefab の生成と破棄は両方で動作した。Effect 付き Prefab の動的生成は Play と Debug Play で失敗し、製品 App で成功した。UI 画像でも読み込み処理に同じ差があった。別に、4,097 個の Object を含む Prefab はプロジェクトから解析できたが、製品ビルドの Cook で拒否された。
- **Component と Script**　初期化と終了の順序、3種類の Component 取得、Main Camera の指定は両方で一致した。Editor で追加できる項目のうち、ライトや LineRenderer は Script から値を編集する API がない。追加 Scene や実行中に生成した Prefab は Play Inspector の編集対象外。
- **入力**　保存済みの入力設定と実行中の割り当て変更は両方で利用できた。一方、ゲームパッドだけで操作すると、Play で押下・解放・切断が届かない場合がある。製品側と共通の GameSession に同じ値を直接渡すと正しく更新された。実機パッドでの製品 App 操作は未検証。

## 対応表の読み方

**実測** は今回実行したテスト・追加検証、**実装** はソースで確認した機能。**未接続** は既存の処理を標準経路から利用できないもの、**未対応** は該当機能が見当たらないもの。**未検証** は動作を断定しない。**対象外** はその機能に要求しない工程。「一時」は今回作成した検証用プロジェクトで、同梱サンプルには含まれない。

## 4　Scene・Prefab・オブジェクト管理

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| O1 起動 Scene | 実装・Scene から World に実体化 | Scene を開く、編集、起動 Scene を指定 | 自身の `scene_instance` | 実測・Cube の X を 0.25 に変更して復元 | 実測・編集中の Scene で開始し、終了後に編集値を保持 | 実測・起動 Scene を Pack から復元 | RotateCube、一時 |
| O2 追加 Scene | 実測・同じ Asset を別インスタンスとして生成 | 複数 Scene の同時編集は未対応 | `load_scene_async`、状態照会、取消、`unload_scene` | 実体の状態は自動保存しない | 実測・二重ロード、取消、片方の解放 | 実測・同じ結果 | 一時、外部の Dungeon |
| O3 Prefab の作成・配置 | 実測・子階層、内部参照、ID の再割り当て | 選択範囲の保存、Assets から編集・追加 | 配置済み Object を検索・操作 | 実測・複数配置、個別変更、参照元を保持 | 配置済みの Scene から開始 | Scene に展開済みの値を Cook | Editor テスト、外部の Dungeon |
| O4 Prefab の実行時生成 | 実測・専用インスタンスで生成 | 既存の `.cueprefab` を指定 | `spawn_prefab_async`、`spawn_prefab`、`destroy` | 定義を保存。実体の書き戻しなし | 実測・通常の Cube は成功。Effect 付きは失敗 | 実測・両方成功 | 一時 |
| O5 参照の解決 | 実測・保存用 ID と世代付き Handle を区別 | 名前変更、Hierarchy で選択 | `find_by_name`、`find_by_id`、`resolve` | 名前変更でも ID を保持 | 実測・同名の別実体を区別、旧参照失効 | 実測・同じ結果 | 一時、外部の RotateCubeTest |
| O6 親子・Active・削除 | 実装・Local と World を同期 | 親替え、子孫ごと削除、Undo／Redo | `set_parent`、`set_active`、`destroy` | 実測・親 ID と Local を復元 | 実測・親変更は次の Tick で確認、別実体への親変更を拒否 | 実測・同じ結果 | 一時、Document テスト |
| O7 追加分の編集・環境 | 実装・環境とインスタンスを区別 | Play Inspector は起動 Scene のみ | 追加分はインスタンスを指定して検索 | 実行中の変更は一時的 | 実装・編集制限を警告 | 追加分の Skybox 切替と音源の自動再生に制限 | SceneStreaming テスト |

### O1〜O2　開始時と実行中の読み込み

- Play は [Editor の Document](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L3669) の現在値を PlayHost へ渡す。追加 Scene は [プロジェクトのファイル](../../Engine/Source/WindowsHost/Private/ProjectSceneAssets.cpp#L246)から読む。製品は [起動 Scene と依存リソース](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L499)を配布物から読む。未保存の編集を含めた Play と最後にビルドした App が一致する保証はない。
- [SceneStreaming](../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L227) が Scene と Prefab の要求を管理する。要求レコードは最大256件で、上限時には失敗・取消済みのレコードを優先して解放し、空きを作れなければ要求を拒否する。これは Object の個数制限とは別。ゲーム側は [非同期 API](../../Engine/Source/Script/Public/Script/Behaviour.h#L466) または [要求 ID と状態を扱う API](../../Engine/Source/Script/Public/Script/GameObject.h#L248)を使える。
- 実測では同じ Room を2回要求し、別の要求をすぐ取り消した。両方の Room にある `Cube` を個別に検索できた。片方を破棄すると古い Handle は解決できず、もう片方の World 座標は維持された。対象の違いを確認するには名前だけでなく [SceneInstance と世代付き Handle](../../Engine/Source/Script/Public/Script/GameObject.h#L130)を使う。

### O3〜O4　配置済みの Prefab と実行時に生成する Prefab

[Prefab 作成](../../Engine/Source/Editor/Private/EditorApplication.cpp#L895)は選択した Object と子孫を保存し、範囲外への Object 参照を拒否する。作成元の Object はそのまま残る。[配置](../../Engine/Source/Editor/Private/EditorApplication.cpp#L998)は Object・Script の ID と内部参照を組み替え、ルートに `prefabSourceId` を記録する。[Source Prefab](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L98) で出所を追える。元のファイルを変更しても配置済みの値に自動反映する仕組みや、差分を元に適用・元に戻す機能はない。Prefab 編集中の入れ子配置と [Prefab を開いたままの Play](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L1889) は無効。

実行時生成では [プロジェクト側の依存一覧](../../Engine/Source/WindowsHost/Private/ProjectSceneAssets.cpp#L314)と [Cook 側の依存一覧](../../cmake/CookGameAssets.ps1#L783)を別々に作っている。前者は Model、Material、スロット別 Material、Audio を列挙する。Effect と UI の画像は [Prefab の読み込み時に必要](../../Engine/Source/Scene/Private/Scene.cpp#L1779)だが、この一覧に含まれない。ファイルが存在していても依存不足になる。

| 同じ Prefab 本文での追加検証 | プロジェクト側の依存数・解析 | Pack 側の依存数・解析 | ゲームの実行結果 |
|---|---|---|---|
| 組み込み Cube のみ | 0・成功 | 0・成功 | Play、Debug Play、製品 App とも生成・破棄成功 |
| Effect を1件参照、自動再生 OFF | 0・`Prefab.pack_dependency_missing` | 1・成功 | Play、Debug Play で `Failed`、製品 App で `Ready` |
| UI Image で Texture を1件参照 | 0・`Prefab.pack_dependency_missing` | 1・成功 | 読み込み・解析まで検証。画面表示は未検証 |

さらに、参照を持たない単純な Object を並べた `Big.cueprefab` では、4,096個（576,506 バイト）は双方で解析できた。4,097個（576,647 バイト）はプロジェクト側では解析でき、[Cook だけが個数で拒否](../../cmake/CookGameAssets.ps1#L625)した。両方とも [本文の上限 8 MiB](../../Engine/Source/Assets/Public/Assets/SceneAssetFormat.h#L7) 以内。今回、起動 Scene から使わない Prefab でもパッケージ作成が停止した。4,097個を同時に World へ生成できるかは調べていない。

### O5〜O7　編集操作とゲーム中の操作で意味が変わる点

| 操作 | Editor | Script／Runtime |
|---|---|---|
| 親変更 | [World の姿勢を保つよう Local を再計算](../../Engine/Source/Editor/Private/EditorApplication.cpp#L1393) | [Local を保持](../../Engine/Source/Runtime/Private/WorldHierarchy.cpp#L12)。更新中の変更は反映境界まで遅延。実測では同じ Tick で親なし、次の Tick で親の Z=3、子の Local Z=0、World Z=3 |
| 削除 | [子孫を含めて削除](../../Engine/Source/Editor/Private/EditorApplication.cpp#L1456)し、Undo 可能 | [単体の破棄](../../Engine/Source/Runtime/Private/World.cpp#L540)で子はルートに残る。まとまり全体の解放には [インスタンスの unload](../../Engine/Source/Script/Public/Script/AsyncRequests.h#L79) を使う |
| 有効・無効 | Hierarchy 上の親子だけで一括停止を想定しない | [Active は個別](../../Engine/Source/Runtime/Private/WorldHierarchy.cpp#L74)。親から子へ自動伝播しない。実測では生成した単体の OFF → ON が成功 |
| 追加 Scene の設定 | Play Inspector の変更対象は起動 Scene のみ | [追加分の制限と警告](../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L639)。追加 Scene の Skybox／IBL は切り替えず、追加 Scene・Prefab の音源は個別停止に対応するまで自動再生を抑止 |

## 5　Component・Script API

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| C1 Component 構成 | 実装・World で型別に管理 | 必須 Transform、追加・削除、値の変更 | 汎用追加・削除は未対応 | 実測・Scene から再構築 | 開始時に構築。Inspector からの構造変更に制限 | Cook 済みの構成で開始 | Scene、Editor テスト |
| C2 型付き取得 | 実装・所有値に複写 | Transform、Camera、Mesh | `get_component<T>` は3種類 | 保存した初期値を使用 | 実測・3種類成功、Cube にない Camera は失敗 | 実測・同じ結果 | 一時 |
| C3 専用操作 | 物理・描画・音声などのシステムへ接続 | Inspector で初期設定 | 下表参照。ライトと線の変更は未接続 | 実行中の上書きは一時的 | 各機能のテストあり、全組み合わせは未検証 | 共通の ScriptRuntime を使用。全組み合わせは未検証 | Dungeon、各機能テスト |
| C4 Script の登録 | 実装・ABI とプロパティの型を検査 | 作成、ビルド、Inspector で追加・順序変更 | `Behaviour`、型登録、公開プロパティ | 型 ID、インスタンス ID、順序と値を保持 | 実測・ゲーム DLL を子プロセスで実行 | 実測・静的リンクしたゲームコードを実行 | RotateCube、一時 |
| C5 コールバック・相互参照 | ScriptSystem が開始・更新・停止を管理 | 有効状態、複数 Script の並び順 | `start`、`on_enable`、`update`、`on_disable`、`stop`、相互呼び出し、Event | 実行中の購読と内部状態は対象外 | 実測・通常の開始から停止まで | 実測・同じ順序 | ScriptRuntime テスト、一時 |
| C6 実行中の編集 | 実装・Host が変更を送受信 | 起動 Scene の Transform と公開プロパティ | 実行中の変更を読み取り可能 | 停止後に自動で書き戻さない | 実測・編集値との分離。動的生成分は未接続 | Editor からの編集は対象外 | EmbeddedPlay、RotateCube 統合テスト |

### C1〜C3　Inspector で扱えるものとゲームから操作できるもの

[Scene の実体化](../../Engine/Source/SceneRuntime/Private/SceneInstantiation.cpp#L141)で追加する12種類に [ScriptComponent](../../Engine/Source/ScriptRuntime/Private/ScriptComponent.cpp#L40) を加え、今回の対象経路で13種類の ECS Component を確認した。[Editor の追加操作](../../Engine/Source/Editor/Private/EditorApplication.cpp#L1730) は11種類。ここには AudioSource が含まれ、Transform・Material・Script は異なる扱いになる。数だけで機能の対応を判断できない。

| 機能 | Editor／保存形式 | 現行 Native C++ からの利用 | 不足・制限 |
|---|---|---|---|
| Transform | 必須。親 ID と Local 姿勢 | `math::floatTransform` の取得、位置・回転・拡縮、World 姿勢の参照 | 取得したコピーを変えても自動反映しない。変更は `transform` または設定 API を使う |
| Camera | 投影設定。編集時の Game View カメラ選択 | `ScriptCamera` の取得・変更、`set_main_camera` と解除 | 実行時の Main Camera は World で1つ。編集時の選択と分け、ゲーム側で明示指定する |
| MeshRenderer、Material | Mesh と Material、スロット別の指定 | `ScriptMeshRenderer`、読み込み済み Material の適用、Base Color と Texture の上書き | [色の変更](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1227)は個体用。共有 Material の全パラメーターを操作する API はない |
| Collider、RigidBody | RigidBody には Collider が必要。Collider 削除時には連動して削除 | [Ray／Sphere／Capsule Cast、力の付与](../../Engine/Source/Script/Public/Script/GameObject.h#L163)、`OnCollisionEnter/Stay/Exit` | 形状と剛体定義をそのまま読み書きする API はない |
| PointLight、DirectionalLight、SpotLight | 種類ごとの光源パラメーター | Object の Transform で移動・回転 | 色、強度、範囲などを操作する専用 API は見当たらない |
| Effect | `.cuefx`、再生設定 | [再生・一時停止・再開・停止、シーク、速度、Seed、パラメーター](../../Engine/Source/Script/Public/Script/Behaviour.h#L187) | 動的 Prefab でのプロジェクト側の読み込みに O4 の不具合 |
| LineRenderer | 線の設定を保存 | Object の Transform を操作 | 点列、幅、色を変更する専用 API は見当たらない |
| GameUi | 要素の種類、初期値、配置、画像など | [値の読み書き](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1609)。書き込みは Bar、Slider、Checkbox の 0〜1 | 配置済み Label と Image の差し替えは未対応。即時 UI は別経路 |
| Script | 1つのリストに複数の Script を順序付きで保持 | 同じゲーム Module 内の型を参照・呼び出し、イベント購読 | 実行中に任意の型を追加・削除する汎用 API はない |
| AudioSource | [Scene の音源設定](../../Engine/Source/Scene/Public/Scene/Scene.h#L186)として保存 | [クリップ再生・バス音量](../../Engine/Source/Script/Public/Script/Behaviour.h#L133) | この経路で独立した AudioSourceComponent は生成しない。追加分の自動再生に O7 の制限 |
| アニメーション | [Mesh の設定](../../Engine/Source/Scene/Public/Scene/Scene.h#L36)に含む | [クリップ再生、速度、再生位置](../../Engine/Source/Script/Public/Script/Behaviour.h#L246)、`on_animation_event` | 独立した汎用取得型はない |

[World 内部の Component 操作](../../Engine/Source/Runtime/Public/Runtime/World.h#L192)と [Script SDK が許可する取得型](../../Engine/Source/Script/Public/Script/GameObject.h#L107)には明確な境界がある。3種類以外にも個別の命令はある。新たに公開する場合は、用途に必要な値と変更操作を決め、World や ECS のポインターをゲームに渡さない。

### C4〜C6　スクリプトの登録から実行、終了まで

1. [Editor の Script 作成](../../Engine/Source/EditorIde/Private/ScriptCreation.cpp#L315)でソースと登録情報を用意し、[ビルド対象](../../cmake/CueGameScripts.cmake#L27)を決める。[Inspector の候補](../../Engine/Source/EditorUi/Private/ScriptInspectorPanel.cpp#L376)にはビルド済みの型情報が必要。未ビルドの新規 Script を名前だけで割り当てる機能はない。
2. [PlayHost は DLL](../../Engine/Source/PlayHost/Main.cpp#L305)、[製品 App は静的な Module](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L211)を使う。両方が [GameSession](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L121) を経由する。調査時の [Script ABI](../../Engine/Source/Script/Public/Script/Abi.h#L13) は23。Editor とゲームのプロセス分離は Play 時の仕組みで、製品内の異常終了を隔離するものではない。
3. [起動時](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L2118)は `start → on_enable → update`、[停止時](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1920)は有効なら `on_disable → stop`。再有効化で `start` は繰り返さない。`on_enable` での [購読](../../Engine/Source/Script/Public/Script/ScriptEvent.h#L48)は[無効化時に回収](../../Engine/Source/Script/Private/Module.cpp#L617)する。`start` での購読は無効期間中に通知を停止する。[Behaviour](../../Engine/Source/Script/Public/Script/Behaviour.h#L48) の `update` 未実装はエラー。`stop(GameObject&)` は現在も `Result<void>`。
4. [Play の変更要求](../../Engine/Source/PlayHost/Main.cpp#L512)は Transform と Script プロパティを扱う。[GameSession](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L466) が起動 Scene を対象として照合する。動的 Scene では同じ Object ID が複数存在し得るため、編集対象を拡張するにはインスタンスの識別と失効確認が必要になる。

## 6　入力・InputManager

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| I1 名前付き Action | 実装・複数割り当て、X／Y 寄与量 | 編集 → 環境設定 → Input Manager | `input_action`、`input_axis`、`input_vector`、`input_button_*` | 実測・`InputSettings.cueinput` の保存・読込 | 実測・既知名成功、未知名エラー | 実測・同じ結果。配布ファイル一致 | 一時、外部の Dungeon |
| I2 実行中の再割り当て | 既存 Action の指定スロットを変更 | 既定の割り当てを編集 | `try_rebind_input`、`rebind_input` | プレイヤー別の永続化は未対応 | 実測・A → B 変更後、B のみ反応 | 実測・変更呼び出し成功。キー応答は直接経路で確認 | 一時 |
| I3 キー・マウス | 押下・保持・解放、移動量、ホイール | Game View のフォーカスと画像領域 | `input()` と Action | 物理状態の保存は対象外 | 実測・キーと移動、キャプチャ解除 | 実装・製品 Window で収集 | RotateCube、Windows 入力テスト |
| I4 ゲームパッド | 実装・XInput 4枠、各16ボタンと6軸 | Pad 番号、ボタン、軸を割り当て | 生のパッド状態と Action | 割り当てのみ保存 | **実測・パッドだけの変化が欠落** | 実装・直接入力。静的 Module での注入成功、実機未検証 | 一時・パッドの入力注入 |
| I5 UI ポインター | 現在位置と押下時点の座標を保持 | Game View の表示領域に変換 | `input()` に絶対座標・リセット情報が届かない | 対象外 | 実測・`hasPointer` が false | 共通の Script 境界。直接経路で同じ結果 | 一時、第3分野の UI テスト |
| I6 複数キーボード・マウス | Windows のデバイス別取得機能あり | プレイヤーへの割り当てなし | デバイス別入力は未接続 | デバイス別設定なし | 標準経路は集約入力 | 標準経路は集約入力 | Platform テストのみ |

### I1〜I2　プロジェクト既定値と実行時変更

- [Input Manager](../../Engine/Source/EditorUi/Private/EditorUi.cpp#L90) で Action 名と [操作・軸ごとの寄与量](../../Engine/Source/EditorHost/Private/EditorInputSettings.cpp#L65)を設定し、プロジェクトの Content 直下に保存する。形式は `formatVersion=1`、[最大256 Action、各32割り当て](../../Engine/Source/Project/Public/Project/InputSettings.h#L16)、ファイルは最大1 MiB。[ファイルなしは空の設定](../../Engine/Source/Project/Private/InputSettings.cpp#L258)として読める。
- [PlayHost](../../Engine/Source/PlayHost/Main.cpp#L370) は Content の保存済み設定を読み、[製品ビルド](../../cmake/PublishGameApp.cmake#L101)は実行ファイルの横に単独の設定ファイルを配置する。[製品 Host](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L905) はそこから読む。今回の双方のファイルは SHA-256 が一致した。[未保存設定の確認](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2776)は終了・プロジェクト変更・ゲームビルド時。編集途中の設定がそのまま Play に入るとは限らない。
- [Script API](../../Engine/Source/Script/Public/Script/Behaviour.h#L297) は未定義の Action を `try_input_action` で判別できる。必須項目向けの `input_action` は失敗を Script の実行境界へ伝える。[再割り当て](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L390)は実行中のセッション内に限る。実測では `Probe` のスロット0をキーボードの A から B へ変更でき、存在しないスロット33は失敗した。

### I3〜I4　ゲームパッド単独の変更が Play に届かない

[EditorHost](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L1415) は [Game View](../../Engine/Source/EditorUi/Private/SceneViewPanel.cpp#L1077) の画像領域を使って入力を送る。[PlayClient::submit_input](../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L2115) はキャプチャ、ポインター、リセット、マウス移動・ホイール、キー・マウスボタンの変化を判定する。パッドの状態は [通信データ](../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L196)に入るが、パッドの変化だけでは送信対象にならない。[Windows 製品 App](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L589) は [入力フレーム](../../Engine/Source/Platform/Windows/Private/WindowsGameInput.cpp#L188)を直接 `GameSession::update` に渡し、この判定を通らない。表示設定の確認中など、製品側でもゲーム入力を明示的に止める場面はある。

同じ入力列を、静的 Module の GameSession に直接渡す経路と、実際の PlayHost 子プロセスへ送る経路で比較した。`Pad` は Pad1 の A ボタン、`Axis` は左スティック X。ポインターを固定し、各操作後に12 Tick 以上待って状態を読んだ。2回とも下記の結果になった。製品 App の実機操作とは区別する。

| 操作順 | 直接入力での接続・A・左 X | Play での接続・A・左 X |
|---|---|---|
| パッドだけを接続 | 接続・OFF・0 | **未接続**・OFF・0 |
| A を押したまま左 X を 0.75 | 接続・ON・0.75 | **未接続・OFF・0** |
| パッドを保ちマウスも移動 | 接続・ON・0.75 | 接続・ON・0.75 |
| パッドだけを離して中立へ | 接続・OFF・0 | **接続・ON・0.75 のまま** |
| キーボード操作 | 接続・OFF・0 | 接続・OFF・0 |
| 左 X だけを 0.50 | 接続・OFF・0.50 | 接続・OFF・**0** |
| マウスも移動 | 接続・OFF・0.50 | 接続・OFF・0.50 |
| パッドだけを切断 | 未接続・OFF・0 | **接続・OFF・0.50 のまま** |
| 入力キャプチャ解除 | 未接続・OFF・0 | 未接続・OFF・0 |

Action 経由と生の A ボタンで同じ欠落が発生した。入力設定を変えてもこの差は解消できない。ゲーム側からは操作の無反応や、離した後にも移動や攻撃が続くように見える。

### I5〜I6　入力の取得範囲

[ゲーム UI](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L275) が使える情報のうち、[Script への転送](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L312)と [SDK の復元](../../Engine/Source/Script/Private/GameObject.cpp#L605)ではポインターの絶対座標、押下位置、`didReset` が渡らない。実際に正規化座標 (0.3, 0.4) を渡しても Script の `hasPointer` は両経路で false だった。マウスの移動量は別項目。UI のクリックがゲーム側にも届く問題は [第3分野](M26-02-Save-Data-GameUI.md)を参照。

[Windows のデバイス別入力](../../Engine/Source/Platform/Windows/Private/WindowsGameInput.cpp#L135)には `enable_device_input` と `take_device_frames` がある。標準の Play と製品 App で別々のキーボードやマウスをプレイヤーに割り当て、Script まで識別して渡す接続は見当たらない。

### 既存サンプルで確認できる範囲

- [同梱の RotateCube](../../Samples/RotateCube/Source/RotateCube.cpp#L30) は WASD と Space をキーから直接読む。Input Manager で Action を編集しても、このコードのキー判定は変わらない。
- 外部の Dungeon は `Assets/Content/Scenes/D02Room.cuescene` の敵2体が同じ Enemy Prefab に由来する。`Assets/Content/InputSettings.cueinput` に名前付きの入力設定がある。別リポジトリの RotateCubeTest は `Source/SceneExamples.cpp` に追加 Scene と Prefab の例がある。今回の比較には、これらのプロジェクトのデータを変更せず一時プロジェクトを用いた。

## 対応の優先順位

以下は改善案。今回の調査では Engine・Editor・ゲームの実装を変更していない。

| 順 | 区分・担当 | 対応案 | 完了を判断するテスト |
|---|---|---|---|
| 1 | 不具合・ScriptPlay | Play の送信条件に各パッドの接続・切断、ボタンの保持と押下・解放、軸の変化を含める。キャプチャ解除時に比較用の状態も初期化する | I4 の各操作で直接入力と一致。押して同じ Tick に離す場合、別スロット、再接続も確認 |
| 2 | 不具合・Scene／WindowsHost／Cooker | 解析済み Prefab から直接依存を列挙する処理を共通化する。単一の定義から Play と Cook の両方を検証する | Cube、Effect、UI Image、両方を持つ Prefab がすべて生成でき、正しい Asset を表示。実際に欠けた場合は参照先 ID を診断 |
| 3 | 既存経路の整合・Scene／Cooker | Object 数と本文サイズの受け入れ基準を統一する。制限を残す場合は編集時点で対象ファイルと理由を表示 | 4,096、4,097、8 MiB 前後を保存・再読込・Play・Cook・Pack 読込で比較し、判断が一致 |
| 4 | 未接続・EditorHost／PlayHost | 起動 Scene 以外の実体を識別できるようにし、読み取りから始めて編集可能な項目を増やす | 同じ Scene を2回読み込み、片方のみに変更が届く。アンロード後の古い操作を拒否 |
| 5 | API と設定・Script／Project | ライト・線の値操作、ポインター情報、プレイヤー別の再割り当て保存を必要な順に追加。既定値とユーザー設定を分ける | Play と製品で変更結果が一致。再起動後にユーザー設定を復元し、プロジェクトの既定値は不変 |
| 6 | 制作機能・Editor／Scene | Prefab の元定義・個別変更・更新規則を定義し、差分表示と適用・取り消しを設計する | 同じ Prefab の2体に元の更新を反映し、片方の位置・個別変更と内部参照を保持。Undo と再読込を確認 |

### 共通化と移行

- [#280 リフレクション](https://github.com/tochouseito/CueEngine/issues/280) には、保存型と実行時の型、参照 Asset の種類、Inspector と Script からの読み書き可否を渡す。依存関係の列挙は同じ定義から行い、エラー表示は各 Host に残す。
- [#281 CueRuntime](https://github.com/tochouseito/CueEngine/issues/281) には、保存用 ID と実行時 Handle、親替えの反映タイミング、初期化・再有効化・購読解除の順序、入力の取得範囲を互換性テストとして引き継ぐ。
- [#282 ゲーム UI](https://github.com/tochouseito/CueEngine/issues/282) では、UI を含む Prefab の依存解決、入力の消費、ポインター座標の範囲を同時に確認する。ゲームが操作に使う座標と、UI 内部の押下時点の座標を区別する。

## 検証範囲

既存の Windows x64 Debug ビルドで関連 CTest **40件全件成功、スキップ0件、106.85秒**。対象には [Editor の Prefab 配置](../../Engine/Tests/Editor/EditorApplicationTests.cpp#L488)、[SceneDocument](../../Engine/Tests/Editor/SceneDocumentTests.cpp#L175)、[SceneStreaming](../../Engine/Tests/GameRuntime/SceneStreamingTests.cpp#L115)、[ScriptRuntime](../../Engine/Tests/Script/ScriptRuntimeTests.cpp#L563)、[入力設定の保存・復元](../../Engine/Tests/Project/ProjectTests.cpp#L284)、[Action](../../Engine/Tests/Script/InputActionMapTests.cpp#L21)、[Windows 入力](../../Engine/Tests/Platform/WindowsGameInputTests.cpp#L29) などを含む。

```powershell
ctest --preset windows-vs2026-debug -j 1 --output-on-failure -R '^Cue\.(Runtime\.(Camera|World|WorldComponentCapacity|GameSession|GameStartup|Simulation|Physics)|Scene\.(RenderComponents|Core|Instantiation|InstantiationCapacity|Prefab|PrefabPack|FileLoading|Script)|Assets\.(Catalog|ResourceManager)|Editor\.(Script|ScriptController|ScriptUi|AssetBrowser|Document|Ui|Application|GameSettings|EmbeddedPlay|EffectPlay|DecalPlay|GameBuild)|Script\.(Runtime|Sdk|InputActions)|Renderer\.SceneExtraction|Platform\.Windows\.GameInput|GameRuntime\.SceneStreaming|WindowsHost\.(InputPacing|ProductSceneAssets)|Project\.(Loading|GameSettingsParity|BuildContract))$'
```

**40件とは別に実施した比較**

- 一時プロジェクトに検証用 Native C++ Script を置き、[RotateCube 統合テスト](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.cpp#L602)で EditorHost を操作した。編集、保存、再読込、Play、Debug Play、Release ビルド後に [製品プロセステスト](../../Engine/Tests/GameRuntime/GameAppProcessTests.cpp#L489)で別の場所に移した App を WARP で起動した。回転確認に加え、各段階のログで Effect 付き Prefab の成否を個別に照合した。初回に親変更の即時反映を仮定した検査が失敗したので、変更した Tick と次の Tick を分けて再検証した。
- O4 の読み込み比較では、同一の3種類の Prefab をプロジェクトの ResourceManager と Cook 済み AssetPack から読み、依存件数と `Prefab::parse_resource` の結果を照合した。個数境界は別のフォルダーで比較した。
- I4 では `Probe=A,1,0`、`Pad=Pad1 A,1,0`、`Axis=Pad1 Left Stick X,1,0` を保存。`GameInputState` で作成した入力を、同一の Script を使う静的 Module と `PlayClient → CuePlayHost` に注入した。これは OS のデバイス取得より後の検証。

**未検証**　物理パッドの抜き差し、複数の実機キーボード・マウス、UI Image 付き Prefab の画素、Effect 自体の再生、すべての Component 変更の実機描画・音声、Editor の手動操作全手順。外部の Dungeon と RotateCubeTest は利用例の参照のみ。一時検証は既存 CTest には未登録のため、上記コマンドだけで追加比較は再実行されない。
