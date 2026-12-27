# RotateCube

CueRuntime の C# スクリプトで Cube を回す、Windows x64 SDK 付属の完成例です。
Visual Studio 2026 の「C++ によるデスクトップ開発」、MSVC x64、Windows SDK、CMake 4.2 以上、PowerShell 7.4 以上を用意します。

## SDK から開く

1. インストールした SDK の `Samples/RotateCube` を、書き込み可能な場所にフォルダごとコピーします。
2. CueHub の「プロジェクト → 追加」でコピー先の [RotateCube.cueproj](RotateCube.cueproj) を選び、コピー元と同じ SDK で開きます。初回に Editor が CMake の設定を生成します。別のプロジェクトからファイルをコピーする必要はありません。
3. ツールバーで `Development` を選び、`Script > Build Scripts` の完了を待ちます。`Play` を押すと Game View で Cube が回ります。映らないときは、起動シーン [RotateCube.cuescene](Content/Scenes/RotateCube.cuescene) の Camera の名前と、スクリプトの `TrySetMainCamera("Camera")` を確認します。
4. Game View をクリックして WASD で移動し、Space で開始時の位置に戻します。`Stop` 後に Cube の Inspector で回転速度、回転の有無、逆回転を変更できます。

## 製品アプリを作る

シーンを保存し、Editor の `Build > Build Settings...` で Windows / x64 / Release を選び、`Build` を押す。
未保存なら `Save and Build` / `Build Saved Files` / `Cancel` を選ぶ。
`Build Saved Files` は未保存編集を保持し、保存 File を配布する。起動対象は Panel に表示する Project の startupScene。
Build 中は `Cancel Build`、成功後は `Run` で製品アプリを起動できる。
製品を閉じるまで再 Build を抑止し、Editor を閉じても製品は独立して動作する。
Build の出力と結果は Panel 内の `Build Log` から確認する。

配布先は `Build/Windows/x64/Release/App`。DLL、アセット、ライセンスを含むフォルダ一式をコピーし、コピー先の `RotateCube.exe` を起動する。
開発用ゲーム DLL の更新と Script Types Reload は製品 Build と別の操作で行う。

## Script の編集と Debug Play

`Script > Open Visual Studio` で、このプロジェクトのワークスペースを開く。

Script の Source は [RotateCube.cs](Source/RotateCube.cs)、型登録と Source の対応表は [ScriptSources.cueide](Source/ScriptSources.cueide)。
Inspector で割当済み Script の `Edit Source` を押すと、`sample.RotateCube` に対応する File を開く。
`Edit > New Script...` で Source と対応表を作成する。CMake は接続入口を自動生成する。
Map の Path は Source Directory 基準で、絶対 Path や `..` は指定しない。

編集後は Play を停止して `Script > Build Scripts` を実行する。
DLL / PDB / Manifest の検証が成功したときだけ Script Types を Reload する。
DLL の構成はツールバーで選択できるため、製品 Build Settings の構成とは別になる。
失敗は Editor の状態と診断で確認し、`Cancel Script Operation` で処理を取り消せる。

Breakpoint を使う場合は Visual Studio で `Update()` 内の実行行に設定し、Editor 上部で `Debug` を選んで `Debug Play` を押す。
Editor は DLL を Build し、DLL 読込前に待機する Play 子へ Native Debugger を接続してから Script を開始する。
通常の `Play` は接続待機を行わない。`Stop` は所有 Play 子を停止する。
旧プロジェクトの移行と復旧には SDK 内の `Tools/CueRuntimeMigration/README.md` を参照する。

Visual Studio から直接 Build する場合は、先に Play を停止して Editor 側の Build / Script 操作の完了を待つ。
外部 IDE の Build は Editor の Project Lock を取得せず、同時実行と自動 Reload は保証しない。
この Sample を移動しても `projectId` は維持する。別 Project として複製するときは新しい ID を割り当てる。
