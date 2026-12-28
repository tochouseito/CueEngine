# CueEngine と Codex の MCP 連携

Preview 61 の開発環境で使う MCP は3つの独立リポジトリで管理する。CueEngine に同梱された M26 版は過去の検証と回帰試験用に残す。Codex には独立版だけを登録し、同名のサーバーを二重に起動しない。

| Codex の名前 | 実装・テストの更新先 | 対象 | ツール数 |
| --- | --- | --- | ---: |
| `cue_engine` | [cue-engine-mcp](https://github.com/tochouseito/cue-engine-mcp) | Engine とゲームの設定、シーン、C# API、ログ、ビルドと CTest | 10 |
| `cue_editor` | [cue-editor-mcp](https://github.com/tochouseito/cue-editor-mcp) | 指定した Editor の状態、Hierarchy、Inspector、起動と明示操作 | 12 |
| `cue_memory` | [cue-memory-mcp](https://github.com/tochouseito/cue-memory-mcp) | プロジェクトの決定事項と調査メモ | 6 |

Editor の [名前付きパイプ](../../Engine/Source/EditorHost/Private/EditorMcpBridge.cpp) と [操作の検証・実行](../../Engine/Source/EditorHost/Private/EditorMcpActions.cpp) は引き続き Engine 側の責務。従来の [回帰試験](../../scripts/InvokeEngineRegression.ps1) はリポジトリ内の PowerShell ラッパーを引き続き使える。配布 SDK とゲームの実行には MCP も Node.js も要求しない。

## 機能差と移行先

比較対象は Engine 側の M26 版（CueEngine の 59f09e6）、独立版の統合前の各リビジョン（Engine 7101926、Editor 62b9ef9、Memory 8ebbe29）。[M26 当時の記録](M26-03-Mcp-Inventory.md) と区別する。

| 旧 MCP | M26 の実装 | 独立版で使う操作 |
| --- | --- | --- |
| `get_project_info` | `project_status` で構成と生成物を照会 | `project_status` に利用可能な Preset と配布 SDK 判定を追加 |
| `build_cue_engine` | `start_build` で標準ビルド | 対象を限定した個別ビルドも可能。構成が違うキャッシュは拒否 |
| `run_demo` で旧デモを起動 | 既に起動した Editor の照会と Play 制御 | `cue_editor.launch_editor` で空の Editor、指定ゲーム、サンプルを起動。旧デモの固定引数は移植しない |
| `run_smoke_test` は起動とログ照合 | `list_tests`、`start_tests`、`run_status`、`read_log` | 上記に加え基本4件を `run_smoke_test` で実行。成否は終了コードと JUnit XML で判定。実際の起動は別の統合試験で確認 |
| `collect_recent_logs` | 実行 ID ごとに読み取り | 開発版 WindowsHost の out/logs、旧 logs、MCP のログを区別。任意のファイルを指定する操作は設けない |
| `list_available_scenes` | 起動シーンのみ | ゲームの contentRoot 以下を再帰検索。名前による絞り込みとページ送りに対応 |
| なし | なし | `search_script_api` で CueRuntime の C# 宣言と文書を検索 |
| `connect_editor`、`get_editor_state` は HTTP を想定 | 専用パイプで状態と編集データを分離 | `editor_status`、`get_scene`。起動したセッションに限定 |
| `list_entities`、`inspect_entity` | `list_objects`、`get_inspector` | 両方を維持し、名前の部分一致を `find_objects` に分離。途中で世代が変われば結果を破棄 |
| `select_entity` | 選択、改名、保存 | `select_object`、`rename_object`、`save_scene`。世代を再照合し、操作権限を確認 |
| `capture_editor_screenshot` は保存先を想定 | 対象ウィンドウを PNG で返す | `capture_editor`。許可された対象だけを撮影 |
| `set_playback_state`、`set_debug_view` は HTTP を想定 | Play 開始・停止 | `start_play`、`stop_play`。ブリッジが受け付けない一時停止、コマ送り、デバッグ表示切り替えは登録しない |
| Markdown の検索・取得・最近の記録・プロファイル・保存 | 独立版のみ | 6操作を継続。保存先を固定し、書き込みは承認と `apply = true` が必要 |

## 別の PC とゲームで使う手順

1. Windows で Node.js 22.12 以上と PowerShell 7 を用意する。3リポジトリの統合版を取得し、各フォルダーで `npm run setup` を実行する。独立版の更新は Engine のリリースと分けて行う。
2. 各リポジトリの `codex.example.toml` にある登録をユーザーの `.codex/config.toml` にまとめる。絶対パスと `[guid]::NewGuid().ToString()` で発行した Editor セッション UUID を設定する。既存の設定を重複させない。ビルド、Editor 起動・操作・撮影、メモ保存の承認設定を維持する。
3. 特定ゲームで使うときは Engine と Editor の両方の `args` に `"--project", "D:/Games/MyGame/MyGame.cueproj"` を追加する。信頼するプロジェクトだけを指定する。複数ゲームで使う場合はセッション UUID も分ける。Engine のプロジェクト設定は Editor での切り替えに自動追従しない。
4. Codex の新しいチャットを開く。ツールが現れない場合は Codex を再起動する。「cue_engine でバージョンとシーン一覧を確認」「cue_editor で RotateCube を読み取り専用で起動し、Cube の Inspector を確認」などと依頼する。
5. 通常起動の Editor には接続しない。未起動の `not_running` は正常。照会用の Editor を操作可能に切り替えるときは、未保存分を確認して閉じ、明示的に操作モードで再起動する。既存ウィンドウの権限は上げない。

ゲームの指定がない場合、Engine のシーン一覧は RotateCube を参照し、Editor はプロジェクト未選択で起動する。Memory のデータは Git 管理外の専用ディレクトリに保存する。Codex 内蔵メモリや別の PC と自動同期しない。

## 統合時の検証

- 独立版の単体テストは Engine 10件、Editor 10件、Memory 3件。実データを使わず、ファイルの境界、接続断、誤った世代、二重起動、保存権限などを試験した。
- Engine で Debug ビルドと再接続、227件の CTest 登録取得を確認。選択した4件と基本4件はそれぞれ合格し、共通3件を除くと計5種類。全227件の回帰試験は対象外。
- Codex CLI とデスクトップ版の一時セッションで28ツールと7リソースを認識し、3サーバーから応答を取得。配布 SDK の実機起動は対象外。

### CueEditor の実機検証

Windows の開発ビルドで Debug 版の CueEditorHost と CuePlayHost を使い、一時コピーの RotateCube に対して独立版 MCP の統合試験を実行した。

| 操作 | 確認した結果 |
| --- | --- |
| 接続・照会 | プロジェクト未選択、選択済み、再接続、名前検索、Inspector の読み取りに成功。読み取り専用のセッションでは改名を拒否 |
| 選択・改名 | Cube を選択して「検証用 Cube」に変更。未保存状態と Undo 可能状態になり、保存前のファイルは変更なし |
| 保存・再起動 | 名前、Scene ID、Object ID と Transform を保持。保存直後と再読込後の Scene ファイルも一致 |
| Play・停止 | 実行状態への移行、Play 中の保存拒否、停止後に編集した値が変化していないことを確認 |
| 撮影 | Play 中と停止後に指定した Editor のみを 1280×720 の PNG で取得。Game View の Cube 2個、Hierarchy と Inspector の変更後の名前を確認。古い世代での撮影を拒否し、撮影の前後で編集情報が一致 |

以前のビルドのゲーム DLL ではソースが同じでも `GameModule.abi_mismatch` が発生した。統合試験は現在の Engine のテンプレートと CMake を使い、一時コピー内で Development 版の DLL を作り直す。元のサンプルには書き込まない。
