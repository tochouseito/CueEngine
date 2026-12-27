# M26-02　カメラ・ライティング・描画設定、プロファイリング・デバッグ、製品ビルド・パッケージングの統合状況

[Issue #276](https://github.com/tochouseito/CueEngine/issues/276) の第13〜15分野。[第1〜3分野](M26-02-Save-Data-GameUI.md)、[第4〜6分野](M26-02-Scene-Components-Input.md)、[第7〜9分野](M26-02-Physics-Animation-Audio.md)、[第10〜12分野](M26-02-Effects-Materials-Assets.md) と同じく、`release` の `b7bd03c` に [#275 のローカル変更](M26-01-Module-Boundaries.md) を含む Windows x64、Native C++ で調査した。

## 結論

- **最優先は描画設定の検証の統一。** 太陽時計・局所霧を使うと、Editor が保存でき、製品の C++ でも読めるデータを、途中の CMake が拒否した。逆に範囲外の露出は CMake だけが受理した。
- **Play と製品でカメラと表示設定は動作した。** ただし Editor で停止中に選ぶカメラと、ゲームの主カメラは独立している。製品は Classic＋Vertex Shader を使い、通常の Play に対する Editor の描画設定をすべては引き継がない。
- **診断の出力先が異なる。** 通常の製品 App では Script の Info と Error がログに残った。埋め込み Play から Editor のログ欄へ通常通知を送る経路がない。製品の GPU レポートは60描画で59件だった。
- **ビルド成功だけでは起動を保証できない。** 不正な入力設定が完了マーカー付きで配布され、起動時に失敗した。入力設定を外して再生成すると起動できた。

## 対応表の読み方

**実測** は今回実行した経路、**共通試験** は両 Host が使う部品の試験。その他はソース上の確認。**未接続** は内部処理があるが標準の操作経路が見当たらないもの、**未対応** は該当する機能が見当たらないもの、**未検証** は実行で未確認のもの。サンプル欄の「一時」は今回だけの検証プロジェクトを示す。Play は特記しない限り Editor に埋め込む Play を指す。表の C・D・B は各行を参照するための記号。

## 13　カメラ・ライティング・描画設定

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| C1 主カメラ | World ごとに有効な1台。未指定を許容 | 停止中の Game View で候補を選択。Scene View は編集用カメラ | `set_main_camera`、`main_camera`、`clear_main_camera` | Camera は Scene／Prefab に保存。停止中の選択は Scene を開き直すと解除 | 実測・Script で選択し、通常／Debug Play とも受信 | 実測・同じ Script で選択。未指定時は下記参照 | RotateCube |
| C2 投影 | 透視投影、垂直 FOV、Near／Far | Camera を追加・削除。投影数値の編集欄が未接続 | `CameraRef` は度、`ScriptCamera` はラジアンとクリップ距離 | Scene の3値を保存。実行時の変更は編集データに戻さない | 実測・0.9 rad、0.2、60 に変更、Near > Far を拒否 | 同じ API を使用。実測値は追加試験 A | 一時、ScriptRuntime |
| C3 環境光と直接光 | 環境光、平行、点、スポットを抽出 | 環境光はメニュー。各ライトは Inspector で色、強度、距離、角度など | Transform で移動・回転。[光量・色・範囲の専用操作は未対応](../../Engine/Source/Script/Public/Script/Abi.h#L364) | Scene は環境光、Scene／Prefab は各光源を保持 | 実測・環境光あり、他3種各1灯の受信 | 起動 Scene を Pack から抽出。灯別の寄与は未検証 | Rig、一時 |
| C4 シャドウ | 平行光、点、スポットの影。影枠と灯数は別管理 | 各光源の影、環境設定の品質、製品の Atlas 設定 | 影の個別変更は未対応 | `castsShadow` は各光源。Atlas は製品設定 | 実測・3種類とも影フラグを受信。影の画素は別の描画試験 | 起動時に Atlas の有無を決定。Editor の影設定全体を引き継がない | SpotLight、PointLightShadow |
| C5 空・環境照明 | Cubemap、回転、拡散・鏡面 IBL | Scene に空と強度・回転を指定 | 実行時の入れ替え・強度操作は未対応 | Scene と参照先を Cook | 起動時の空を表示。Scene を破棄した後の反映に要確認点あり | 起動 Scene の生存を見て空を切り替える。IBL は対応描画方式のみ | Skybox 試験 |
| C6 照明・描画方式 | Classic／Modern、VS／Mesh、照明、LOD、カリングなど | 環境設定と製品設定を分離。製品設定のプレビューあり | `hardware_status` で対応・利用・要求・有効を照会。経路選択は未対応 | 製品の照明方式、画面端／Billboard LOD などのみ保存 | 通常は Editor の選択。製品プレビュー時だけ両 View に製品設定を適用 | Classic＋Vertex Shader、Lambert、トライリニア。Forward／Clustered Forward／Deferred から選択。Deferred 時に GBuffer | 一時、BuildUi |
| C7 画面効果・天候 | ヴィネット、画面効果、解像度倍率、天候・時刻・局所霧 | グラフィックス設定から調整して製品用に保存 | 効果のパラメーター操作は未対応 | 実測・`postProcess` v4／v5 とも読み戻し成功 | プロジェクト読込時に画面効果とヴィネットを初期化。以後はプレビュー設定による | **実測・v5 は CMake 構成失敗**。C++ の起動設定解析は v5 に対応 | PostProcess、追加試験 B |
| C8 画面・表示先 | 解像度、アスペクト、モード、モニター、Hz、FPS、同期 | Game View、製品ビルド設定 | `display_settings`、`set_display_settings` | 初期値はプロジェクト設定。実行中の要求と区別 | [Game View へ反映し停止時に復元](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L3855)。実測・FPS 設定48→37 | 実ウィンドウに反映。モードやサイズ等の変更は15秒以内に確認、未承認なら復元 | 一時、WindowsHost.Display |

### 設定を変えたのに表示が一致しない場合

- **カメラ**　[停止中の選択](../../Engine/Source/EditorUi/Private/SceneMenuBar.cpp#L220) と [World の選択](../../Engine/Source/Runtime/Private/WorldHierarchy.cpp#L178) は別管理。[RotateCube](../../Samples/RotateCube/Source/RotateCube.cpp#L17) のように開始時に選択する。低水準の [取得処理](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1090) は未選択でも空ハンドルを返して成功する。`Result::has_value()` だけでは選択の有無を判定できない。[第5分野](M26-02-Scene-Components-Input.md) の投影設定は [編集処理](../../Engine/Source/Editor/Private/EditorApplication.cpp#L2025) と [Script](../../Engine/Source/Script/Private/GameObjectRef.cpp#L160) にあり、[Inspector](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L1733) は透視投影の表示のみ。
- **光源と影**　[光源編集](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L1497) → [Scene 保存](../../Engine/Source/Scene/Private/Scene.cpp#L2139) → [抽出](../../Engine/Source/SceneRuntime/Private/RenderSceneExtraction.cpp#L69) → [Play 転送](../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L1144)。[平行16灯、点＋スポット計16,384灯](../../Engine/Source/RenderData/Public/RenderData/RenderScene.h#L108) に対して、[影は点16灯・スポット64灯まで](../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L389)。[超過分は警告](../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L13107) し、直接照明は維持する。
- **空と IBL**　[空の設定](../../Engine/Source/EditorUi/Private/SceneMenuBar.cpp#L52) と [Cook](../../cmake/CookGameAssets.ps1#L1381) が成功しても、[IBL の条件](../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L193) は Classic＋Vertex Shader＋Forward 系。今回の Deferred 試験で IBL は評価していない。[埋め込み Play](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2464) が開始時の Scene を参照し続ける場合、[独立 Play](../../Engine/Source/PlayHost/Main.cpp#L744) や [製品](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L634) と起動 Scene 破棄後の空が異なる可能性がある。実機の切り替えは未検証。
- **設定の優先順位**　[通常の Play と製品プレビューの分岐](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2056) では、プレビュー時に照明、2種類の LOD、粒子予算、ヴィネット、画面効果を上書きする。[製品起動時に決まる影やバッファ予算](../../Engine/Source/EditorHost/Private/EditorGraphicsPreferences.cpp#L370) まで再現する機能ではない。[製品側の経路](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L445) に Mesh Shader、Modern、個別フィルターなど Editor の全選択を渡す設定はない。[表示変更の確認](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L750) は実ウィンドウの変更が対象で、上限 FPS だけの変更では表示されない。

## 14　プロファイリング・デバッグ

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| D1 フレーム診断 | CPU、GPU パス、待機、入力遅延の平均・p95・最大など | [「表示 → 診断」](../../Engine/Source/EditorUi/Private/SceneMenuBar.cpp#L562)またはログ欄の stats | 個別の統計取得 API は未対応 | 直近120件などをメモリに保持。診断パネルの表示状態は保存先未確認 | Editor の計測値。子の Script 時間とは別 | Editor パネルはなく、検証起動でレポート出力 | TimingSamples、MainFrameGraph |
| D2 Script のログ | 重大度0～3、UTF-8、最大4,096バイトの通知を Host へ渡す | ログ欄はエラー・通知・Script／Build の最新状態。通常の Script ログ履歴は未接続 | `report`。通知だけでは Script を停止しない | 通常製品はユーザー別のファイル。検証起動は出力先を制限 | 実測・Info／Error の呼び出し後も両 Play が回転を継続。親へのログ転送は見当たらない | 実測・引数なしで両方を同一ログに記録 | 一時、DiagnosticRouting |
| D3 異常終了と停止 | Host エラーと通常の診断通知を分ける | 実行失敗、接続待ち PID、ビルド状態を表示 | `report(2, …)` は実行失敗の通知とは別 | 失敗状態は実行単位 | 子のエラーを IPC 経由で親へ返す。プロセスを分離 | 起動失敗は終了コードと標準エラーへ。通常時はダイアログも使用 | 入力設定の異常系 |
| D4 Debug Play | デバッガー接続・親の開始許可を待って DLL 読込 | ゲーム構成と Debug Play は別の選択。未設定時は Development | アタッチ操作は Host 担当 | `Intermediate/Editor/Settings.cueuser` に projectId と構成 | 実測・Debug DLL、テスト用ネイティブデバッガーで開始・停止 | 静的登録。Debug Play の接続待ちは通らない | RotateCubeIntegration |
| D5 TracyX・Trace | CPU 区間、GPU パス、転送・メモリ、フレーム連携。詳細 Trace は別設定 | CMake で明示的に組み込む。Viewer は別プロセス | ScriptSystem 内の計測あり。ゲーム作者向け任意区間 API は未確認 | 設定はビルド単位。Trace 出力・画像は別制御 | Editor と子で接続先が異なる。子の更新時間は子を調べる | 単独 App も Debug／Development で選択可。Release は対象外 | Profiler.Core、TraceExport |
| D6 GPU 診断 | HLSL の出力・アサート、読戻し、Profiler 直近128件 | 必要なシェーダーとパスへの組込みが前提 | Script から GPU 診断を直接発行する API は未対応 | メモリで保持。Logger／接続中の TracyX に転送 | 描画担当の Editor 側で扱う | 共通基盤。全パスで自動収集するものではない | DX12MainFrameGraph 試験 |
| D7 製品検証 | 起動、静的登録、更新・描画数、GPU 集計、画像を記録 | Build の Run とは別に exe の引数で指定 | 検証引数・収集は Host 担当 | 絶対パスを指定してレポート・画像を出力 | Snapshot 受信と回転を試験側で観測 | 実測・1描画で GPU 0件、60描画で59件。全件回収の保証なし | 一時、追加試験 A |

### どの処理を観測しているか

- **Editor とゲームの区別**　[診断パネル](../../Engine/Source/EditorHost/Private/EditorDiagnostics.cpp#L87) に出る計測元は [Editor の Host](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L1648)。[埋め込み Play](../../Engine/Source/EditorHost/Private/EditorPlayServices.cpp#L70) は子の [更新処理](../../Engine/Source/PlayHost/Main.cpp#L560) に独立した FrameController を使い、子の Render コールバックは空。[固定更新は60 Hz](../../Engine/Source/WindowsHost/Public/WindowsHost/GameFramePolicy.h#L11) で、表示上限の変更とは別。Script の負荷は子の [ScriptSystem](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L2394) を見る。
- **通常通知と実行失敗**　[Script の入力検証](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1793) 後、[Play](../../Engine/Source/PlayHost/Main.cpp#L445) と [製品](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L194) がそれぞれ重大度を変換する。埋め込み時は子に通常の Logger を登録する処理が見当たらず、[未登録時の経路](../../Engine/Source/Foundation/Private/Diagnostics.cpp#L48) は [Debug／Development 限定](../../Engine/Source/Foundation/CMakeLists.txt#L22) の [緊急出力で本文最大700バイト](../../Engine/Source/Foundation/Windows/Private/EmergencyOutput.cpp#L13)。[IPC の Error](../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L1860) は実行失敗用。[Editor ログ欄](../../Engine/Source/EditorUi/Private/SceneViewPanel.cpp#L1296) に `report` の履歴はない。子のデバッガー出力そのものは未採取。
- **ビルド構成**　[ゲーム構成の読み戻し](../../Engine/Source/EditorHost/Private/EditorGameSettings.cpp#L168) と [アタッチ](../../Engine/Source/EditorHost/Private/EditorScriptController.cpp#L295) は独立。[接続期限は120秒](../../Engine/Source/PlayHost/Main.cpp#L238)。[TracyX の依存設定](../../cmake/CueTracyX.cmake#L4) は既定 OFF、localhost 接続、[組込みは開発2構成](../../Engine/Source/Profiler/CMakeLists.txt#L13)。実測した CMake キャッシュは Engine が `CUE_ENABLE_TRACYX=ON`、`CUE_ENABLE_TIMING_TRACE=OFF`、Editor が別途生成した製品ビルドが `CUE_ENABLE_TRACYX=OFF`。画像取得の [環境変数](../../Engine/Source/Profiler/Private/TracyProfiling.cpp#L185) も別指定。Viewer の接続・記録は未検証。
- **計測の読み方**　[GPU 診断の履歴](../../Engine/Source/Profiler/Private/GpuDiagnostics.cpp#L15) と [製品の GPU 時間](../../Engine/Source/GameHost/Windows/Private/AppValidation.cpp#L241) は別。後者は完了番号が0または前回と同じなら追記せず、[停止前のループ](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L816) で採取を終える。最後の GPU 処理が0 ms だったとは判断できない。`completedRenders` と `gpuFrame=` の行数を併記し、未回収分は統計から外す。

## 15　製品ビルド・パッケージング

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
| B1 プロジェクトと SDK | Hub が Engine を導入し ProjectTool で作成・検証 | プロジェクトを開く。ゲームのビルドは Editor 側 | 生成・導入は制作ツール担当 | `.cueproj` に版、方式、起動 Scene、ゲーム Target など | プロジェクトの DLL を読み込む | ソース版と配布 SDK 用の CMake に対応 | ProjectTools.Create、GameSdkCMake |
| B2 ビルド設定 | Windows x64、Debug／Development／Release | タイトル、exe 名、表示、照明、LOD、予算、Build／Cancel／Run | 表示の実行時変更のみ。ビルド操作は対象外 | `AppBuildSettings.cueappsettings` v1～9。欠落時は既定値。構成選択は別 | Play 用ゲーム構成と製品構成は独立 | 実測・Debug Play 後、Release の `CueAudit.exe` と日本語タイトルを生成 | BuildUi、GameSettingsParity、一時 |
| B3 起動内容 | Scene、Script、入力設定、GameSession | 編集中の変更を保存するか保存済みファイルを使うか選ぶ | 実行中の Scene 操作は共通。配布起点を変更する機能は対象外 | 製品は `.cueproj` の `startupScene` を採用 | 編集中の Scene を子へ転送 | 保存した起動 Scene を Asset ID で指定。別の Scene を開いていても自動で切り替わらない | RotateCubeIntegration |
| B4 ビルド方式 | ゲーム DLL と静的ライブラリを同じコードから用意 | Build Scripts と製品 Build、Visual Studio 用構成を分離 | 同じ登録とコールバック | 生成先・構成ごとに成果物を識別 | 実測・Debug DLL を子で実行 | 実測・静的登録、ゲーム DLL の同梱なし | GameBuildArtifacts、一時 |
| B5 Cook と再生成 | Shader、Scene、参照資産を Cook。入力設定は別ファイル | 製品 Build で実行、状態・ログを表示 | 読込時にプロジェクトと Pack で参照先が変わる | `Assets.cuepak`、任意の `InputSettings.cueinput` | プロジェクト上のデータを使用 | 実測・入力設定追加・削除で再発行。無効な版でもパッケージ生成は成功 | 追加試験 C、[第12分野](M26-02-Effects-Materials-Assets.md) |
| B6 成果物の確認 | 所有リスト、起動設定、完了マーカー、起動 Scene、Cook 済み Shader を検査 | 生成後に検証して実行可否を判断 | 対象外 | 既知の配布物を更新。未管理の同名ファイルは保護 | 製品フォルダは不要 | 実測・App フォルダを移動先へ複製し、別の作業ディレクトリから起動。起動時だけ検出する異常あり | GameBuildService、追加試験 C |
| B7 配布の範囲 | Windows 用 Runtime、ライセンス。Hub／Engine の配布とは別 | ゲームの出力先は App フォルダ | 対象外 | Release では今回の配布リストに PDB／PIX なし | 開発環境の依存を利用 | 他 PC の前提検査、ゲームの署名・インストーラー作成は標準操作に見当たらない | Packaging.Contracts、移設試験 |

### どの設定とファイルが製品に入るか

- [Hub の Engine 導入](../../Tools/CueHub/Core/EngineInstallService.cs#L120)、[作成・起動](../../Tools/CueHub/Core/ProjectService.cs#L22)、[ProjectTool](../../Engine/Source/ProjectTools/Private/ProjectCreator.cpp#L318) で制作環境を準備する。[配布 SDK](../../cmake/CueGameSdk.cmake#L58) は同梱 Cooker を使える。今回実機で使ったのはソース版。[タグ起点の配布処理](../../.github/workflows/tagged-release.yml#L1) は Hub／Engine 用。
- [Build パネル](../../Engine/Source/EditorUi/Private/BuildPanel.cpp#L177) の設定は [最小の対応版で書き出す](../../Engine/Source/ProjectBuild/Private/GameAppSettings.cpp#L269)。外側の `formatVersion` と内部の `postProcess` の版は独立。[読込失敗時](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L3110) は上書きを抑止。[Play の開始](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L3669) と [製品の起点](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L3097) が分かれる。
- [IDE 用設定](../../Engine/Source/ProjectBuild/Windows/Private/GameWorkspace.cpp#L135) には `cue-engine` と `cue-app` があり、[Editor のビルドサービス](../../Engine/Source/ProjectBuild/Windows/Private/WindowsGameBuildService.cpp#L394) は別の生成先を使う。[CMake の依存](../../cmake/CueGameProject.cmake#L675) では `Cue.GameApp` の入力に Cook 結果を反映し、`Cue.GameAppPackage` は `Cue.GameProjectBuild` も更新する。ゲーム DLL を生成する理由は [開発用の成果物の整合](Hub-Distribution-Validation.md#L79) にある。App フォルダの実行は静的登録。
- [ファイル配置](../../cmake/PublishGameApp.cmake#L315) と [Windows の依存物](../../cmake/Platforms/WindowsGame.cmake#L11) を確認。`Build/Windows/x64/Release/App` の今回の管理対象は exe、`GameStartup.cueapp`、`GamePackage.cuepackage`、`Content/Assets.cuepak`、音声 DLL 3本、ライセンス4本の計11ファイル。ほかに `.cue-app-owner` と `.cue-app-files` がある。完了マーカーは全ファイルの内容を保証しない。コピー中の失敗から旧一式に戻せる保証もない。
- [Editor の生成後検証](../../Engine/Source/ProjectBuild/Windows/Private/WindowsGameBuildService.cpp#L504) は途中の設定変更を検知し、出力の名前・GPU 画像予算・表示・照明などを照合する。一方で出力側との照合に画面効果、CPU キャッシュ、待機件数、Scene 資源設定が含まれない。[起動時の照合](../../Engine/Source/GameRuntime/Private/GameStartup.cpp#L339) はプロジェクト・構成等の識別が対象。[外部 Runtime の前提](../Decisions/0018-build-target-and-standalone-game.md#L57) があるため、開発 PC 内の移設成功だけで第三者 PC の動作は保証できない。

## 不足と対応順

| 順 | 区分・担当 | 対応案 | 完了を判断するテスト |
|---|---|---|---|
| 1 | 不具合・ProjectBuild／CMake | C7・B2 の版、列数、値域の判定を共通化。設定生成前に共通パーサーで検証する | v1～5 を Editor 保存から製品起動まで往復。露出 ±12 は受理、範囲外・列不足・未知版は同じ段階で拒否 |
| 2 | 不具合・パッケージング | B5・B6 の入力設定を完了マーカー出力前に解析。生成された設定と必要な Runtime の照合を補う | 破損した入力や欠落 DLL を完成扱いにしない。未設定は合法。既存の正常な配布物を保護 |
| 3 | 未接続・診断 | D2 の Script 通知を重大度・発生元付きで親へ渡し、件数上限と欠落数を持つ履歴を用意する | 両 Play で Info と Error が1回ずつ表示。通知連打時にも停止でき、実行失敗と混ざらない |
| 4 | 未接続・Editor／Script | C1～C3 の投影数値を Inspector で編集可能にする。主カメラ未選択の理由を表示。ライト操作の公開範囲を決める | 編集・Undo・再読込・Play・製品の値を比較。無効な投影とライト値を同じ条件で拒否 |
| 5 | 差の確認・Renderer | C5・C6 で起動 Scene 破棄後の空と、プレビューと製品の有効設定を比較表示 | Scene 追加・破棄時の空、Deferred での IBL 無効理由、影予算の適用時期を確認 |
| 6 | 計測・テスト | D5・D7 の構成差と未採取数を明示。必要なら停止時の GPU 回収を追加。長いパッケージ試験は分割を検討 | 1／60描画で採取済み・未採取の合計が一致。個別の再発行試験が制限時間内に完了 |

### 重複と移行

- [#275 の境界](M26-01-Module-Boundaries.md) に沿い、描画の有効条件は Renderer、ゲーム状態は GameRuntime、ツール操作と診断の出力先は Host に残す。共通化候補は画面効果の版・値域、Script の重大度変換、配布前と起動時の入力検査。開発用 DLL と製品用静的登録、停止中と実行中のカメラは目的が異なるため削除候補にしていない。
- [#280 リフレクション](https://github.com/tochouseito/CueEngine/issues/280) に Camera の単位と値域、ライトの項目、画面効果の版・既定値・制約を引き継ぐ。Inspector と保存形式、Cook、製品設定の一致を検査できる形にする。
- [#281 CueRuntime](https://github.com/tochouseito/CueEngine/issues/281) に主カメラの無効参照、表示要求と反映後の値、ハードウェア状態、Script 通知と実行失敗の区別、計測対象プロセスを引き継ぐ。

## 検証範囲と再現方法

**既存テスト**　Windows x64 の既存 Debug ビルド。初回は51件中50件成功、1件時間切れ、スキップ0件、530.08秒。`Cue.Project.GameAppCMake` は360.06秒で時間切れ。単独で再試行し355.71秒で成功した。合計51種類すべてに成功実績があるが、[制限360秒](../../Engine/Tests/CMakeLists.txt#L887) との差は4.29秒。並行負荷が原因かは未特定。以下の追加試験は51件に含めない。

~~~powershell
ctest --preset windows-vs2026-debug -j 2 --output-on-failure -R '^Cue\.(Math\.Projection|Runtime\.(Camera|GameSession|GameStartup)|Scene\.(RenderComponents|Core|Instantiation|Script)|Foundation\.Timing(Trace|Samples)|Profiler\..*|Logging\..*|Editor\.(PerformanceSettingsEditing|BuildUi|GameBuild|SceneViewDebug|GameSettings|ScriptController|Ui|Application|Document|ScriptUi)|Script\.(Sdk|Runtime)|Renderer\.(SceneExtraction|DX12\.(SpotLight|PointLightShadow|PostProcess|DebugViews|Skybox|MainFrameGraph))|WindowsHost\.(Display|PerformanceSettings|Hardware)|Project\.(Loading|BuildContract|GameBuildArtifacts|GameBuildTarget|GameBuildService|GameSettingsParity|GameCMake|GameAppCMake|GameSdkCMake|GameWorkspace)|ProjectTools\.(Create|Cli)|Packaging\.Contracts)$'
ctest --preset windows-vs2026-debug -j 1 --output-on-failure -R '^Cue\.Project\.GameAppCMake$'
~~~

- 第13分野は [Scene の描画 Component](../../Engine/Tests/Scene/SceneRenderComponentsTests.cpp#L41)、[カメラ操作](../../Engine/Tests/Script/ScriptRuntimeTests.cpp#L2089)、DX12 の SpotLight、PointLightShadow、Skybox、PostProcess、DebugViews、WindowsHost.Display など。個別試験の成否と複合シーンでの表示確認を分けた。
- 第14分野は TimingSamples、TimingTrace、Profiler.Core、TraceExport、Logging.DiagnosticRouting、[GPU 診断の回収](../../Engine/Tests/Renderer/DX12MainFrameGraphTests.cpp#L978) など。
- 第15分野は GameBuildService、GameSettingsParity、GameWorkspace、GameSdkCMake、Packaging.Contracts、[F5 用と配布用の再生成](../../Engine/Tests/Project/GameAppCMakeTests.cmake#L455)、[未管理ファイルの保護](../../Engine/Tests/Project/GameAppCMakeTests.cmake#L547) など。

### 追加試験 A　同一プロジェクトで Play と製品を比較

1. [RotateCube 統合試験](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.ps1#L39) と同様に新規作成。Scene v16 に環境光、平行光・点光源・スポットライト各1灯を設定し、3灯とも影を有効化。製品設定は `CueAudit.exe`、タイトル「調査 276」、800×600、上限48 FPS、Deferred、ヴィネットあり、GPU 画像予算192 MiB。初期値は一時ファイルと Editor 共通の保存 API で準備し、再読込値を照合。
2. [EditorHost 試験](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.cpp#L311) の一時コピーを実 GPU に切り替え、[受信 Snapshot](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.cpp#L293) を記録。EditorApplication で Cube の X を0から0.25に編集、保存・再読込。通常 Play と [テスト用デバッガー](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.cpp#L145) を使う Debug Play で回転、停止後の編集姿勢、[製品ビルド](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.cpp#L633) まで成功。
3. 各実行で Script から Camera を主カメラに指定し、投影を変更。`report` の重大度0と2を送信。8更新目に再取得し、25更新目から回転した。製品のカメラ未指定試験では主カメラへの設定だけを省いた。製品は NVIDIA GeForce RTX 3060、Windows x64 Release で実行した。

| 実測項目 | 通常 Play／Debug Play | Windows Release App |
|---|---|---|
| 投影・不正値 | 両方で 0.9 rad／0.2／60。Near 5、Far 2 を拒否 | 同じ3値と拒否を確認 |
| 表示の要求値 | 両方で800×600、上限48→37、幅0を拒否。受信データも37 | 同じ設定値と拒否。最終画像800×600。実 FPS の測定ではない |
| Mesh Shader 状態 | 両方で対応あり・利用可・要求なし・無効 | 対応あり・利用不可・要求なし・無効 |
| 描画 | 通常 Tick 28、Debug Tick 27 で画角0.9、環境光あり、3灯と影フラグ受信 | 静的登録、94更新・60描画、X は0.25のまま回転行列が変化。正常終了 |
| Script のメッセージ | 両方で呼び出し後も更新継続。ログ欄への到達はソース調査 | 通常起動で `%LOCALAPPDATA%/CueEngine/RotateNative/logs` に Info／Error を確認。ログの保存先は `applicationName` 由来 |

**製品の観測条件**　[検証引数](../../Engine/Source/GameHost/Windows/Private/AppValidation.cpp#L173) で `--frames N --validation-gpu --validation-report <絶対パス>`、60描画では `--validation-image <絶対パス>` も指定。検証付き描画は [ファイルログと Debug 出力を無効化](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L311) するので、通常起動は別に行った。通常起動では非表示のウィンドウにタイトル「調査 276」を確認し、対象を限定して終了メッセージを送った。

| 主カメラ | 完了描画 | GPU 行 | DeferredLighting が正の行 | レポート |
|---|---:|---:|---:|---|
| 指定 | 1 | 0 | 該当なし | `hasCamera=true`、正常終了 |
| 指定 | 60 | 59 | 59 | `hasCamera=true`、正常終了 |
| 指定なし | 60 | 59 | 0 | `hasCamera=false`、正常終了 |

2枚の最終画像を RGB で比較すると480,000画素のうち65,564画素が異なった。カメラ未指定でも `GameObject::main_camera().has_value()` は成功を返した。選択の判定には [`Behaviour::main_camera()` の参照](../../Engine/Source/Script/Public/Script/Behaviour.h#L394) の有効性を使う。今回の画像比較は主カメラの有無について行い、両 Host の同一 Tick や影の個別の画素一致までは確認していない。

### 追加試験 B　画面効果の保存・構成・起動を個別に照合

[Editor と同じ保存・読込](../../Engine/Source/ProjectBuild/Private/GameAppSettings.cpp#L205) と [製品と同じ CMake 関数](../../Engine/Tests/Project/AppSettings/CMakeLists.txt#L5) を別々に実行。外側の版は7。正常にビルド済みの App を複製し、`GameStartup.cueapp` の `postProcess` 行だけを差し替えて `--validate-only` でも確認した。v5 の製品ビルドを通した結果ではない。

| 入力 | Editor の C++ | 製品 CMake 構成 | 製品起動設定の検証 |
|---|---|---|---|
| v4、66項目、露出12、雨量0.5 | 保存・再読込一致 | 成功 | 成功、終了0 |
| v5、73項目、上記に太陽時計、18.25時、局所霧 X=-15・半径6・濃度0.45 | 保存・再読込一致 | `Invalid Cue App post-process settings` | 成功、終了0 |
| v4 の露出だけファイル上で13に変更 | `GameAppSettings.post_process` | 成功 | `GameStartup.post_process`、終了1 |

[太陽時計](../../Engine/Source/EditorHost/Private/EditorGraphicsPreferences.cpp#L77) と [局所霧](../../Engine/Source/EditorHost/Private/EditorGraphicsPreferences.cpp#L104) は [保存時](../../Engine/Source/EditorHost/Private/EditorGraphicsPreferences.cpp#L806) に [v5 の追加項目](../../Engine/Source/RenderData/Public/RenderData/ScenePostProcessFormat.h#L53) を使う。[CMake](../../cmake/CueGameProject.cmake#L504) は v1～4 の文字種・列数だけを検査する。C++ の [露出範囲](../../Engine/Source/RenderData/Public/RenderData/SceneDisplay.h#L168) は ±12 で、[起動時](../../Engine/Source/GameRuntime/Private/GameStartup.cpp#L278) にも検査する。範囲外の例はファイルの手動変更を想定しており、Inspector から13を保存できたという意味ではない。

### 追加試験 C　再パッケージ化と配布先の確認

追加試験 A と同じ一時プロジェクトを使った。

1. App 一式を別フォルダに複製し、作業ディレクトリをさらに別にして `--validate-only` に成功。これは [起動データと Session の開始・停止](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L905) が対象で、実描画は追加試験 A で確認した。
2. `Assets/Content/InputSettings.cueinput` に `formatVersion=2` の1行だけを追加。`cmake --build <製品ビルド先> --config Release --target Cue.GameAppPackage` が成功し、同内容のファイルと完了マーカーが出力された。生成 exe の `--validate-only` は `InputSettings.formatVersion` で終了1。入力ファイルを外して再生成すると配布先からも消え、終了0に戻った。[配布時](../../cmake/PublishGameApp.cmake#L101) はファイルの種類を確認するだけで、[内容の検査](../../Engine/Source/Project/Private/InputSettings.cpp#L167) は [Play](../../Engine/Source/PlayHost/Main.cpp#L373) と製品の読込時に行う。異常系の Play は未実行。
3. `dumpbin /dependents` で exe の `MSVCP140.dll`、`VCRUNTIME140.dll` などへの依存と、配布リストにそれらが含まれないことを確認。音声は exe → `vorbisfile.dll` → `vorbis.dll`／`ogg.dll`。外部 Runtime 未導入 PC での起動は未検証。

**未検証**　Editor の手操作、独立ウィンドウの Play、Visual Studio 自体のアタッチと F5、TracyX Viewer の接続、モニター切替と15秒の復元動作、起動 Scene 破棄後の空、製品での全描画方式と画素一致、Hub 経由の新規導入、別 PC での配布試験。今回は調査資料のみを追加し、エンジン・サンプル・テスト定義に修正を加えていない。
