# RotateCube

CueRuntime の C# スクリプトを使うサンプル。保存済みの Cube には `sample.RotateCube` を割り当てている。
`Script > Build Scripts` の完了後、`Play` で回転を確認する。Game View にフォーカスを移すと
WASD で移動し、Space で開始時の位置に戻る。Inspector で回転速度、回転の有無、逆回転を変更できる。
新規プロジェクトの `RotateCube` テンプレートは回転とカメラ指定だけの短い例を使う。

起動 Scene は `.cueproj` の `startupScene=Scenes/RotateCube.cuescene` で指定する。
Path は Content Root 基準。
Scene 形式は [ADR-0012](../../Docs/Decisions/0012-scene-format-and-instantiation.md)、
Camera / Mesh の拡張と描画経路は [ADR-0014](../../Docs/Decisions/0014-camera-and-initial-scene-rendering.md) を参照する。

Repository Root で Build 後、以下のように Editor を起動する。

```powershell
& ./out/build/windows-vs2026/bin/Debug/CueEditorHost.exe --project ./Samples/RotateCube/RotateCube.cueproj
```

起動引数を省略した場合は Editor のファイルメニューからこのサンプルを開く。
他の CWD から起動する場合は `.cueproj` の絶対 Path を渡すか、その CWD からの相対 Path を渡す。

Editor の `Build > Build Settings...` で Windows / x64 と Debug / Development / Release を選び、`Build` を押す。
未保存なら `Save and Build` / `Build Saved Files` / `Cancel` を選ぶ。
`Build Saved Files` は未保存編集を保持し、保存 File を配布する。起動対象は Panel に表示する Project の startupScene。
Build 中は `Cancel Build`、成功後は `Run` で製品アプリを起動できる。
製品を閉じるまで再 Build を抑止し、Editor を閉じても製品は独立して動作する。
Build の出力と結果は Panel 内の `Build Log` から確認する。

配布先は `Build/Windows/x64/<構成>/App`。この Directory 一式をコピーする。
Tool の配置を変えた場合は Editor の生成時設定を更新する。
開発用ゲーム DLL の更新と Script Types Reload は製品 Build と別の操作で行う。

## Script の編集と Debug Play

`Script > Open Visual Studio` で、このプロジェクトのワークスペースを開く。
Visual Studio と .NET Framework 4.8 Reference Assemblies が必要。
連携用 `VisualStudioBridge.exe` は Engine の MSBuild 時に生成して Editor 横へ配置する。
操作ごとの NuGet Restore / `dotnet run` は行わない。

Script の Source は `Source/RotateCube.cs`、型登録と Source の対応表は `Source/ScriptSources.cueide`。
Inspector で割当済み Script の `Edit Source` を押すと、`sample.RotateCube` に対応する File を開く。
`Edit > New Script...` で Source と対応表を作成する。CMake は接続入口を自動生成する。
Map の Path は Source Directory 基準で、絶対 Path や `..` は指定しない。

編集後は Play を停止して `Script > Build Scripts` を実行する。
DLL / PDB / Manifest の検証が成功したときだけ Script Types を Reload する。
DLL の構成はツールバーで選択できるため、製品 Build Settings の構成とは別になる。
失敗は Editor の状態と診断で確認し、`Cancel Script Operation` で処理を取り消せる。

Breakpoint を使う場合は Visual Studio で Source に設定し、Editor の `Debug Play` を押す。
Editor は DLL を Build し、DLL 読込前に待機する Play 子へ Native Debugger を接続してから Script を開始する。
通常の `Play` は接続待機を行わない。`Stop` は所有 Play 子を停止する。
CueRuntime の対応範囲と検証手順は [移行記録](../../Docs/Research/M26-07-CueRuntime-Scripts.md) を参照する。

Visual Studio から直接 Build する場合は、先に Play を停止して Editor 側の Build / Script 操作の完了を待つ。
外部 IDE の Build は Editor の Project Lock を取得せず、同時実行と自動 Reload は保証しない。
連携の責務と制限は [ADR-0020](../../Docs/Decisions/0020-editor-ide-and-debug-play.md) を参照する。

`.cueproj` の形式と所有権は [ADR-0009](../../Docs/Decisions/0009-project-loading.md) を参照する。
この Sample を移動しても `projectId` は維持する。別 Project として複製するときは新しい ID を割り当てる。
