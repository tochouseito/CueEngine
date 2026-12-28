# M26-03　CueEngine／CueEditor MCP の所在と検証手順

> これは M26 時点の記録。現在の接続先、旧 MCP との機能差とセットアップは [独立版の手順](Mcp-Standalone.md) を参照。

[#277](https://github.com/tochouseito/CueEngine/issues/277) の開始時点の調査。対象は開発環境と起動中の Editor。製品 App の依存関係には含めない。

## 1〜3 の実装結果

[CueEngine MCP](../../Tools/CueEngineMCP/README.md) を開発ツールとして追加した。旧 MCP の登録から下記サーバーへの切り替えには、クライアントの起動先を `Tools/CueEngineMCP/Server.mjs` に変更する必要がある。

| 対象 | 検証結果 |
|---|---|
| 1 プロジェクト照会 | Debug・Development・Release、Engine のバージョン、対象ゲームの有無、RotateCube の起動 Scene、キャッシュと既存バイナリを取得。未構成時に出力フォルダを作らないことを確認 |
| 2 ビルド | stdio で `start_build` を呼び、`codex_build.ps1` の Debug ビルドを実行。実行 ID で構成生成から MSBuild の終了まで追跡し、終了コード0を取得 |
| 3 テストとログ | Debug で206件を列挙。指定した4件が合格。別の ID で `Cue.RotateCube.NativeCppAuthoring` を実行し、約312秒後の成功と実行ログを取得 |

テストは起動時に指定できる時間より長くても、短い照会を繰り返して収集できる。出力は実行 ID ごとに分け、古い失敗ログを参照しない。結果の取り違えを防ぐため、同一チェックアウトでの操作を排他する。実行中のクライアント切断に備え、[ワーカー](../../Tools/CueEngineMCP/Worker.mjs) が結果の書き込みまでを担当する。

[自動試験](../../Tools/CueEngineMCP/Tests/Server.test.mjs) で、未登録名・重複名・任意のコマンドやパスの拒否、未実行・失敗・スキップ・不正な XML、異なる Project のキャッシュ、日本語のログ分割、実行中の排他、エラー終了時の診断を確認した。[統合試験](../../Tools/CueEngineMCP/Tests/Integration.mjs) は公式 SDK のクライアントを使い、実際のビルドとテストを起動する。

独立ワーカーに切り替えた後、開始するたびにクライアントとサーバーを切断し、再接続して同じ ID を照会した。Debug ビルド（終了コード0）、回帰試験4件、RotateCube 統合試験1件が成功した。最後の試験は CTest で293.39秒。別接続から終了後に全ログを読み、Play・Debug Play・製品ビルドと製品2回の各90フレーム描画を確認し、JUnit のテスト名・件数・成否と照合した。MCP 自体の自動試験は8件成功。Development と Release の Engine 全体ビルド、Codex のユーザー設定からの起動は未検証。

## 4　CueEditor との通信

[CueEditor MCP](../../Tools/CueEditorMCP/README.md) は指定された Session の Editor に限り、`editor_status` からプロセス ID、Project と Scene の有無、Play の状態を取得する。通信の受け渡しは [EditorMcpBridge](../../Engine/Source/EditorHost/Private/EditorMcpBridge.cpp) が担当し、Editor の所有スレッドで Frame の処理後に読み取る。通常起動と製品 App に接続口はない。

[実機試験](../../Tools/CueEditorMCP/Tests/Integration.mjs) で、未起動、Project 未選択、終了、同一 Session での再起動、RotateCube の一時コピーを開いた状態を確認した。未実装の要求と過大な要求を拒否し、受信が止まった接続を回収した後も照会できた。終了後に Project と Scene のファイルが照会前とバイト単位で一致した。

## 5〜9　Editor の照会と明示的な操作

通常起動時は通信を受け付けない。`--mcp-session` は照会専用を保つ。操作には Editor の `--mcp-control` と MCP 側の `--allow-control`、画面取得には独立した `--allow-capture` が必要。操作時には直近の照会から受け取った Scene ID と世代を [Editor の所有スレッド](../../Engine/Source/EditorHost/Private/EditorMcpActions.cpp) で照合する。読み取りで取得する値は常に編集正本であり、Play 中の実行値とは区別する。

| 対象 | 実機試験で確認したこと |
|---|---|
| 5　Scene・Hierarchy・Inspector | 親 ID と名前、Cube のメッシュと座標を取得。照会前後の選択・Dirty・Undo／Redo・編集世代とファイル内容が一致 |
| 6　選択・改名・保存 | 照会専用起動時は操作を拒否。操作用の一時コピーでは期限切れ、選択前の古い要求を拒否し、選択、改名、未保存と Undo の状態、明示保存を確認 |
| 7　Play | Development のゲームを別プロセスで開始。Running 中の保存を拒否し、停止後に編集正本の値が変わっていないことを確認 |
| 8　画面取得 | テスト用 Editor のクライアント領域を PNG として取得し、シグネチャと 1280 × 720 の寸法を確認。非表示で一色の画像しか返らない場合は無効として扱う |
| 9　自動検証 | 同じ Session で Editor を再起動。改名した名前を再読込し、再起動前の世代による操作を拒否 |

Windows の Debug 版 Editor と RotateCube のコピーを使い、下記の両方で終了コード 0 を確認した。コマンド例の Development ディレクトリは、同じ Project の `GameModule.cuebuild` を含むビルド成果物を指す。テスト用 MCP クライアントは、接続占有の検証に 2 秒、操作の検証に 15 秒の期限を指定した。ビルド並行中の起動直後に照会のタイムアウトを観測したため、状態待ちでは全体の期限内で読み取りだけを再照会する。編集要求は再送しない。

```powershell
npm --prefix Tools/CueEditorMCP test
node Tools/CueEditorMCP/Tests/Integration.mjs out/M26Bench/Game/Build/Windows/x64/Development --visible-capture
```

Node 側の単体試験は 8 件成功。クライアントは MCP の公式 SDK で直接接続し、利用者の Codex 設定は変更していない。Development と Release の Editor、別 Project への切替中の実機試験、大規模 Scene での応答時間は未検証。

## 旧 MCP の所在

| 対象 | この PC の登録内容 | 確認結果 |
|---|---|---|
| `cue_engine` | リポジトリの親にある `cue-engine-mcp/dist/index.js` を Node.js で実行 | 指定ファイルと親リポジトリがない |
| `CUE_ENGINE_MCP_CONFIG` | `CueEngineDevRef/.codex/mcp/cue-engine-mcp.config.json` | 指定ファイルがない。現行の CueEngine のパスとも異なる |
| `cue_editor` | リポジトリの親にある `cue-editor-mcp/dist/index.js` を Node.js で実行 | 指定ファイルと親リポジトリがない |

調査時のセッションに両 MCP のツールは公開されていなかった。現行の Tools・Engine/Source、ローカルの CueEngineLegacy とその `origin/developRef` の追跡ファイル、確認したアーカイブの上位ディレクトリに同名の実装は見つからなかった。GitHub 連携から検索できる tochouseito 所有の範囲でも取得できなかった。非公開の別リポジトリやほかの PC にあるかは未確認。旧版固有の機能を推測で実装済みと扱わない。

## 既存の実装と不足

| 操作 | 既存の入口・正本 | MCP で必要なこと |
|---|---|---|
| サンプル情報 | [RotateCube.cueproj](../../Samples/RotateCube/RotateCube.cueproj) と [CMakePresets.json](../../CMakePresets.json) | 対象 Project・起動 Scene・選べる構成と、実際の生成物の有無を区別する |
| ビルド | [codex_build.ps1](../../scripts/codex_build.ps1) | 構成と対象を検証して実行し、開始時に実行 ID を返す。経過と最後の終了コードを別に取得する |
| テスト | [CTest の登録](../../Engine/Tests/CMakeLists.txt) | 登録済みの試験を選び、テスト名、件数、失敗、スキップ、所要時間を実行ごとに記録する |
| ログ | ビルドとテストの出力、[EditorHost](../../Engine/Source/EditorHost/Public/EditorHost/EditorHost.h) の `log_file_path()`、`play_log_history()` | 実行 ID と発生元で絞り、件数・サイズ上限を設ける。任意パスの読み取りは公開しない |
| Scene と Play | [EditorHost.cpp](../../Engine/Source/EditorHost/Private/EditorHost.cpp) の `project()`、`scene()`、`play_state()`、`play_view_snapshot()` | 編集中の Scene と Play の実体を区別する。Project 未選択・停止中を接続失敗と混同しない |
| 選択と Inspector | [SceneDocument](../../Engine/Source/Editor/Public/Editor/SceneDocument.h) の主選択・追加選択・未保存状態、各 Object の定義 | Owner Thread で値を複製する。照会のために選択や履歴、Scene ファイルを変更しない |
| 明示操作 | [EditorApplication](../../Engine/Source/Editor/Private/EditorApplication.cpp) の選択・編集と [EditorHost の保存](../../Engine/Source/EditorHost/Private/EditorHost.cpp) | 状態照会とツールを分ける。対象を再照合し、不一致・未確定の操作・上書き確認待ちを拒否。既存の変更履歴と保存確認を通す |

## 最初の検証

調査時の Debug ビルドで登録された CTest は206件。次の4件を既存実行ファイルで実行し、4件合格、失敗・スキップともに0件だった。MCP 経由の試験ではない。

```powershell
ctest --preset windows-vs2026-debug --show-only=json-v1
ctest --preset windows-vs2026-debug --no-tests=error -R '^Cue\.(Editor\.(Document|Ui|Application)|Runtime.SaveSlots)$' --output-on-failure --output-junit result.xml
```

別の実行の `LastTestsFailed.log` には、修正済みの `Cue.RotateCube.NativeCppAuthoring` の名前が残っていた。[修正後の再検証](M26-02-Fixes-18-21.md) は成功している。直近の結果の判定には、同じ実行の終了コードと JUnit XML を用い、古いファイルや前回の結果を採用しない。

存在しないテスト名を指定する試験では `--no-tests=error` を付けて終了コード8、XML 上の実行件数0を確認した。結果ファイルが存在しても、実行件数0は合格として扱わない。

## 操作案

| 担当 | 照会 | 明示的に依頼されたときだけ行う操作 |
|---|---|---|
| Engine | `project_status`、`list_tests`、`run_status`、`read_log` | `start_build`、`start_tests` |
| Editor | `editor_status`、`list_objects`、`get_inspector` | `select_object`、`rename_object`、`save_scene` |

Editor は照会ごとに接続先のセッション、Project、Scene、対象 Object の ID を返す。操作時には現在の ID と編集世代を再確認する。同一の Scene を開き直した場合も前の操作を引き継がない。実行中のゲームの情報は Play の状態と区別して返し、編集用 Object の値を実行中の値として表示しない。

通信待ちのスレッドから直接 `EditorHost::scene()` を呼ぶと `nullptr`、`play_state()` は `Idle` になる。Owner Thread への受け渡しに失敗した場合は期限切れとして報告し、期限を過ぎた未実行の編集をその後のフレームで実行しない。

## 受け入れ試験の順番

1. 読み取り専用で Project と構成を確認する。未ビルドでも状態が分かり、照会によって Configure が開始されないことを確認する。
2. サンプルのビルドと少数のテストを実行し、結果とログの ID を照合する。0件、失敗、中断、別の実行結果の取り違えを試す。
3. [#276 の検証用 Project](M26-02-Integration-Summary.md) を使い、`Cue.RotateCube.NativeCppAuthoring` の完了まで追跡する。CTest の制限は1,200秒。直近の成功は約305秒で、旧設定の1呼び出し180秒を超えるため、処理中の状態を問い合わせられるようにする。
4. テスト専用の Editor で、Scene・選択・Inspector・Play の照会前後で選択 ID、Dirty、Undo／Redo、保存ファイルの内容が変わらないことを検査する。未起動、起動後の切断、応答期限切れを別の結果で返す。
5. 明示した編集を一時 Project だけで実施する。対象 ID と変更前後、保存対象、再読込結果を照合し、Project 切り替え後に届いた古い操作は拒否する。外部の利用者が開いている Project に自動で接続しない。

## 実行結果

Debug の CueEditor と RotateCube の一時コピーで、照会、読み取り専用接続からの変更拒否、選択、
改名、Undo 状態、保存、Play、Play 中の保存拒否、停止を確認した。
画面を表示する試験では 1280×720 の PNG を取得し、再起動後に保存名と古い世代の操作の拒否を確認した。
非表示ウィンドウの撮影に成功する保証はない。画像を取得できない場合はエラーを返す。
Codex の接続設定を自動では書き換えない。
