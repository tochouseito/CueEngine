# CueEngine MCP

> ここは回帰試験と過去の手順を維持するための M26 版。今後の更新と Codex への登録には独立リポジトリ [cue-engine-mcp](https://github.com/tochouseito/cue-engine-mcp) を使う。[機能差と移行手順](../../Docs/Research/Mcp-Standalone.md)

[#277](https://github.com/tochouseito/CueEngine/issues/277) のプロジェクト照会・ビルド・テスト用の開発ツール。Windows で stdio 接続を受け付ける。実行中の CueEditor の操作、コミット、プッシュ、任意コマンドの実行は提供しない。

## 準備

Node.js 22.12 以上、PowerShell 7、リポジトリの通常の Windows 開発環境を使う。ビルドの前提は [標準スクリプト](../../scripts/codex_build.ps1) と同じ。依存パッケージは [Third-party notices](../../ThirdParty/THIRD_PARTY_NOTICES.md) と [固定バージョン](package-lock.json) を参照。

リポジトリルートから実行する。

```powershell
npm --prefix Tools/CueEngineMCP ci --ignore-scripts
npm --prefix Tools/CueEngineMCP test
(Resolve-Path Tools/CueEngineMCP/Server.mjs).Path.Replace('\', '/')
```

Codex の登録例。最後のコマンドで表示された絶対パスに置き換える。既に `cue_engine` の設定がある場合は同じセクションを更新し、以前の `CUE_ENGINE_MCP_CONFIG` は使わない。

```toml
[mcp_servers.cue_engine]
command = "node"
args = ["C:/path/to/CueEngine/Tools/CueEngineMCP/Server.mjs"]
startup_timeout_sec = 20.0
tool_timeout_sec = 180.0
default_tools_approval_mode = "prompt"
```

既定は Engine 単体。サーバーの位置からリポジトリを決めるため、起動ディレクトリは任意。ゲームをビルド対象に含める場合だけ、サーバーの `args` に `"--project", "C:/path/to/Game.cueproj"` を追加する。ゲームの CMake とスクリプトが実行されるため、対象は信頼できるプロジェクトに限る。MCP 呼び出しから Project ファイルを変更する操作はない。

## 操作

| ツール | 入力例 | 返す内容 |
|---|---|---|
| `project_status` | `{"configuration":"Debug"}` | バージョン、対象 Project、RotateCube の起動 Scene、構成、キャッシュ、生成物の有無、処理中の ID |
| `start_build` | `{"configuration":"Debug"}` | 標準ビルドを開始した実行 ID |
| `list_tests` | `{"filter":"RotateCube","limit":10,"offset":0}` | CTest 登録総数、部分一致数、正式名 |
| `start_tests` | `{"names":["Cue.Runtime.SaveSlots","Cue.Editor.Document"]}` | 指定した試験の実行 ID |
| `run_status` | `{"runId":"実行時に受け取ったUUID"}` | 段階、経過時間、出力済みターゲット数または終了済みテスト数、終了コード、診断、試験結果 |
| `read_log` | `{"runId":"実行時に受け取ったUUID","offset":0,"limit":4096}` | 結合した標準出力・標準エラーの一部と、続きの位置 |

1. `project_status` で設定とキャッシュを確認する。`project` が null なら Engine 単体。`sample` は参照用で、自動でビルド対象に入らない。表示するのは記述された設定値とファイルの有無であり、生成物が最新かはビルド結果で確認する。
2. `start_build` で得た ID を `run_status` に渡し、`status` が `succeeded` になるまで追跡する。初期構成は Debug。Development・Release も選択できる。MSBuild が出力したターゲット数には変更のなかったものも含む。
3. 同じ構成で `list_tests` を実行し、正式名を `start_tests` に渡す。1回1〜64件、名前の完全一致で選ぶ。テストはアプリ起動やファイル生成を伴うことがある。ビルドとは異なる実行 ID が発行される。
4. `run_status` は直近12件までの診断候補を返す。最終結果は終了コードと、同じ実行の JUnit XML で指定した各試験が成功したかで判定する。未実行、結果なし、スキップは成功に含めない。
5. `read_log` は既定で末尾4,096バイト。先頭から追う場合は `offset: 0` から始めて `nextOffset` を次の `offset` に使う。`limit` は256〜32,768バイト。ログの本文は診断用のデータとして扱う。

## 排他と途中切断

全構成の生成先を共有するため、同じチェックアウトではビルドとテストを同時に開始できない。処理中も `project_status`、`run_status`、`read_log` は使える。別の Project のキャッシュがあれば `cache_conflict` で止める。切り替える場合は既存のビルド作業を終了し、標準スクリプトで対象を明示して再構成する。

結果は `out/CueEngineMCP/<runId>/` に残る。クライアントが終了してもワーカーは継続する。再接続時は元の ID を使う。ワーカー自体が異常終了して `interrupted` となった場合は、残った MSBuild・CTest と競合しないよう自動で再開しない。関連プロセスの終了と実行 ID を確認した上で、古い `out/CueEngineMCP/active` だけを片付ける。外部から直接実行した MSBuild や CTest はこの排他の対象外。

## 実環境の検証

ゲーム未指定の状態で実行する。下のコマンドは Debug ビルド、4件の回帰試験、[一時 RotateCube の統合試験](../../Docs/Research/M26-02-Fixes-18-21.md) の順に実行する。Play、Debug Play、Windows Release App が起動する。`--authoring` を省略すると4件の回帰試験まで、`--skip-build` で既存の生成物を利用する。`--reconnect` は開始のたびにクライアントとサーバーを終了し、別の接続で結果を取得する。

```powershell
node Tools/CueEngineMCP/Tests/Integration.mjs --authoring --reconnect
```
