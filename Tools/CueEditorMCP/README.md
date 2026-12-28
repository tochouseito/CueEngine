# CueEditor MCP

> ここは過去の検証を再現するための M26 版。今後の更新と Codex への登録には独立リポジトリ [cue-editor-mcp](https://github.com/tochouseito/cue-editor-mcp) を使う。[機能差と移行手順](../../Docs/Research/Mcp-Standalone.md)

[#277](https://github.com/tochouseito/CueEngine/issues/277) の Windows 開発ツール。MCP クライアントから stdio で照会を受け、同じ PC の指定した CueEditor と名前付きパイプで通信する。既定では編集内容の照会だけを許可する。ビルドやテストの実行は [CueEngine MCP](../CueEngineMCP/README.md) が担当する。

## 起動

Node.js 22.12 以上と PowerShell 7 を使う。リポジトリのルートで依存を導入し、MCP 対応の Editor をビルドする。通常の Editor 起動では通信を有効にしない。

```powershell
npm --prefix Tools/CueEditorMCP ci --ignore-scripts
pwsh -NoProfile -File scripts/codex_build.ps1
$session = [guid]::NewGuid().ToString()
$session
(Resolve-Path Tools/CueEditorMCP/Server.mjs).Path.Replace('\', '/')
Start-Process -FilePath .\out\build\windows-vs2026\bin\Debug\CueEditorHost.exe -ArgumentList '--mcp-session', $session, '--project', 'Samples/RotateCube/RotateCube.cueproj'
```

Project を選ばず起動するときは `'--project', 'Samples/RotateCube/RotateCube.cueproj'` を省く。セッションは小文字の非ゼロ UUID。複数の Editor にはそれぞれ異なる値を使う。

Codex で利用する場合は、次の例のパスと UUID を先ほど表示した値に置き換え、既存の `cue_editor` の起動先を更新する。セッションは MCP サーバーの起動時に固定する。

```toml
[mcp_servers.cue_editor]
command = "node"
args = ["C:/path/to/CueEngine/Tools/CueEditorMCP/Server.mjs", "--session", "<UUID>"]
```

## 照会

`editor_status` の引数は `{}`。次のような結果を返す。Project と Scene の有無は Editor 側の状態を表す。

```json
{
    "status": "connected",
    "session": "b24fb85c-a887-4987-aa6d-dc45d47bd635",
    "protocolVersion": 1,
    "pid": 1234,
    "hasProject": true,
    "hasScene": true,
    "playState": "Idle"
}
```

| status | 意味 |
|---|---|
| `connected` | 指定した Session から今回の要求に一致する有効な応答を受信 |
| `not_running` | 初回の接続成功前に指定の接続先がない。起動中、通常起動、UUID の指定違いも含む |
| `disconnected` | 応答中に切断、またはこの MCP サーバーで接続成功後に接続先が消失 |
| `timeout` | 接続待ちと応答受信を合わせた期限を超過。既定 2,000 ms。起動引数 `--timeout-ms` で 50〜30,000 ms を指定可能 |
| `protocol_error` | バージョンや要求 ID、セッションの不一致、書式違反、応答サイズ超過 |
| `unavailable` | アクセス拒否などの通信エラー。`code` に原因を返す |

各要求で再接続する。同じ Session で Editor を再起動した場合は新しい PID を確認できる。照会中に Editor を起動したり、他の Session を探したり、直前の値を返したりしない。

## Scene を調べる

1. `get_scene({})` で編集正本の Project、Scene、主選択と追加選択数、Dirty、Undo／Redo、Play 状態、操作可否を確認する。
2. 応答の `scene.sceneId` と `scene.generation` を次の各ツールの `sceneId` と `generation` に指定する。
3. `list_objects` で定義順の Hierarchy を取得する。親子は `parentId` でたどる。`nextOffset` がある間はその値を `offset` に指定して続きを取得する。
4. `get_inspector` に `objectId` を加えると、選択を変えずに対象の名前、親、Prefab 参照と Component の保存値が取得できる。`fields` は保存形式のキーと文字列値を保つ。実行中も `source` は `authoring` であり、Play 内の Game Object の実行値は含まない。

## 許可を必要とする操作

編集と Play を使う場合は Editor の起動引数を `--mcp-session <UUID>` から `--mcp-control <UUID>` に変更し、MCP サーバーにも `--allow-control` を追加する。片方しか許可していない場合は操作できない。各操作は本人が対象と内容を明示したときに限る。クライアント側の実行承認も有効にしておく。

| ツール | 共通の sceneId・generation 以外の引数 | 処理 |
|---|---|---|
| `select_object` | `objectId` | 対象だけを選択する |
| `rename_object` | `objectId`、`name` | Undo できる変更として改名する。自動保存しない |
| `save_scene` | なし | 開いている Scene を現在のファイルに保存する。別名や外部変更の上書きが必要な場合は拒否する |
| `start_play` | なし | 既存のビルドを使って未保存の編集内容で Play を開始する |
| `stop_play` | なし | 所有する Play の停止を要求する。完了は `editor_status` で確認する |

操作後は `before` と `scene` を比較できる。必ず新しい `scene.generation` を使う。Scene の再読込・Project 切替・他の操作で対象が変わると `stale_target` を返す。接続中に期限を超過した要求は Editor 側でも実行前に拒否する。送信後の通信断などで `outcome: "unknown"` になった場合は再送せず、まず結果を照会する。

撮影は独立に MCP サーバーの `--allow-capture` で有効にする。`capture_editor` に同じ `sceneId` と `generation` を指定すると、PID・Session・Window クラスを照合し、Editor のクライアント領域を PNG で返す。撮影前後に世代が変化した場合や、有効な画面を取得できないときは拒否する。デスクトップの画像やディスク上の一時画像を使用しない。

## 通信の範囲

- パイプはローカルの所有者に限定し、同じ名前の二つ目のサーバーを作らない。UUID は接続先の識別用。コマンドラインを参照できる同一ユーザー内での秘密や認証には使えない。
- 1 接続 1 要求。従来の `CUE_EDITOR_MCP/1 STATUS <要求UUID>` はそのまま使用できる。拡張要求は `CUE_EDITOR_MCP/2 <要求UUID> <期限のUnix時刻ms> <操作> <世代> <Scene ID> <対象> [名前]` とし、応答は `CUE_EDITOR_MCP/2 <要求UUID> <Session> <JSON>` とする。各行は LF 終端。拡張要求は最大 2,048 バイト、応答は最大 65,536 バイト。大きすぎる Inspector は `reply_too_large` を返す。
- Editor がフレーム間で処理し、受信途中で止まった接続を受付から 3 秒後のフレームで破棄する。モーダルダイアログやデバッガー停止中は応答が遅れることがある。
- 製品 App にサーバーや Node.js 依存は含まれない。

## 検証

```powershell
npm --prefix Tools/CueEditorMCP test
node Tools/CueEditorMCP/Tests/Integration.mjs
node Tools/CueEditorMCP/Tests/Integration.mjs --visible-capture
```

自動試験はテスト専用のパイプを使う。統合試験には Debug 版 Editor と、現行 SDK でビルドした RotateCube の Development 成果物が必要。既定の `Samples/RotateCube/Build/Windows/x64/Development` 以外で作成した場合は、`Integration.mjs` の第1引数に `GameModule.cuebuild` を含むディレクトリを指定する。

統合試験は新しい Session で Editor を起動し、RotateCube の一時コピーだけを編集する。終了時は試験用の PID と Session を照合し、既に起動中の Editor には接続しない。非表示の Window は黒一色になる場合があるため、撮影の試験は `--visible-capture` を指定したときだけ対象 Editor を表示して行う。
