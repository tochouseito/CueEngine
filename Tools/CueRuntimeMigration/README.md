# CueRuntime 移行と復旧

対象は `scriptMode=native-cpp` または方式未指定の `.cueproj` と、v2 の `ScriptSources.cueide`。Windows の PowerShell 7.4 以上を使う。ゲームと Editor を閉じ、ファイルの変更を止めて実行する。

開発用チェックアウトと配布 SDK は CueRuntime のみで新規作成・実行する。旧プロジェクトは元の SDK で開くか、この手順で複製して移行する。
旧 C++ の入力は `Tests/Fixtures/Legacy` に隔離した。比較用 DLL は元のゲームをビルドでき、現行の Loader が Script ABI をサポートする旧 SDK で作成する。旧版と移行版の ABI はそれぞれの SDK と照合する。
配布 SDK では `engine.cueengine` のあるフォルダから以下の手順を実行する。SDK には Samples と Dungeon の C# 移行例を同梱している。移行元の Dungeon プロジェクトとそのアセットは別途用意する。自動検証スクリプトはソースリポジトリにのみ含まれる。

## 1. 調査

```powershell
$tool = './Tools/CueRuntimeMigration'
$project = Read-Host '移行元の .cueproj のフルパス（引用符なし）'
& "$tool/Migrate.ps1" -Project $project
```

引数が `-Project` だけならファイルを変更せず、JSON で移植対象と API の確認候補を返す。

- `known-source` は元のファイルの内容、型 ID、登録名の一致を確認できるもの。改行を LF に統一して SHA-256 で既知の本文と比較する。サンプル RotateCube、テンプレート RotateCube、Empty3D 用にそれぞれ用意した C# ソースを使う。
- `manual-required` は手動移植が必要なもの。C++ のコードが少しでも変わればこちらに分類する。`ApiReview` は呼び出し名などの字句検索に基づく候補。コメントの一致や検出漏れもあり、一覧が空でも動作の互換性は保証されない。
- `supplied` は `-Scripts` の下に対応する手動移植済み C# があるもの。たとえば `Player/Move.cpp` には `Player/Move.cs` を用意する。登録名、型 ID、プロパティ ID、スキーマ、単位、既定値を合わせる。`-Scripts` は既知の移植例より優先する。実際の変換と型検査は移行時に実行する。
- `OtherNativeFiles` は登録されていない C++ とヘッダー。別ファイルの関数、CMake の `target_sources`、ファイル名に依存する処理を個別に確認する。

[C# 対応範囲](../../Engine/Source/CueRuntime/Compiler/README.md) と [Dungeon 8 型の移植例](Examples/Dungeon/README.md) を参照。

手動移植した C# と補助コードをまとめて使う場合は、移植元と別のフォルダに登録型の .cs と
`Native/` を置き、`-Scripts` で指定する。`-ReplaceNativeSources` を明示した場合に限り、
新しいコピーの Source から従来の C++、ヘッダーと直下の CMakeLists.txt を除外し、Native の .cpp を
DLL と静的ライブラリに追加する。元のビルド設定のカスタマイズはバックアップを参照して移す。
移行先だけ現行の SDK に合わせるには、v2 のプロジェクトに `-TargetEngineVersion` で
`Engine/Version.json` と同じ版を指定する。いずれも既存フォルダへの書き戻しは行わない。

## 2. 退避と別フォルダへの移行

```powershell
$work = Read-Host 'バックアップと移行先を作る既存の親フォルダ（移行元の外）'
$sdkVersion = (Get-Content -LiteralPath './Engine/Version.json' -Raw | ConvertFrom-Json).version
& "$tool/Migrate.ps1" -Project $project -Backup "$work/Before" -Destination "$work/After" -TargetEngineVersion $sdkVersion
```

上記は `engineVersion` のある形式 2 の例。形式 1 や版指定のないプロジェクトでは `-TargetEngineVersion $sdkVersion` を省略する。移行後は Hub の「追加」で `After` 内のプロジェクトを登録する。

`-Backup` と `-Destination` は親ディレクトリが存在する未使用のパスにする。元の Project、移行先、退避先の重複や親子関係、リンクを含むコピーは拒否する。手動移植が残る場合は `-Backup` だけを指定すると現在の状態を退避できる。

退避対象は Project 直下の Build・Intermediate と、すべての .git・.vs を除いたファイルと空フォルダ。サブモジュールは現在ローカルにある実データを含む。Git の履歴・管理ファイル、ローカルにないアセット、PC の別領域にあるセーブと SDK は別途保全する。退避先の `Backup.json` には移行前の方式・バージョン、対象一覧、各ファイルの SHA-256、解析結果が入る。署名されたアーカイブではないため、信頼できる保管先を使う。

移行時は全登録型の C# を検査してから、別ディレクトリのコピーに C# を追加して Script 対応表と `scriptMode` を更新する。元の C++ も比較用にコピーするが、登録は C# に切り替わる。既存 Scene・Prefab とエンジンのバージョン指定は維持する。古い SDK から移行する場合は、移行先だけを CueRuntime 対応 SDK に切り替え、Play、Debug Play、製品 App、セーブ読込を確認する。移行の成功だけではゲーム内容の同一性は保証されない。

## 3. 旧 SDK に戻す

```powershell
& "$tool/Restore.ps1" -Backup "$work/Before" -Destination "$work/Restored"
```

退避ファイルの件数・パス・ハッシュを照合し、新しいフォルダに元のプロジェクトを復元する。復元先の `.cueproj` に残る `engineVersion` と同じ SDK を Hub で選ぶ。未指定なら移行前に記録した SDK を使う。Build と Intermediate は旧 SDK で再生成する。移行先で編集を続けた内容は自動では移さない。

## 自動検証（ソースリポジトリのみ）

リポジトリのルートから実行する。最後の3コマンドはビルド済みの CueEngine Debug 版を使う。`-DdungeonSources` はオプションで、指定すると復元した旧 C++ の実装にも同じ試験を適用する。

```powershell
pwsh -NoProfile -File Engine/Source/CueRuntime/Compiler/Tests/Verify.ps1
pwsh -NoProfile -File Tools/CueRuntimeMigration/Tests/Verify.ps1
cmake -S Tools/CueRuntimeMigration/Tests -B out/CueMigrationTests -A x64 "-DdungeonSources=C:/path/to/Restored/Assets/Source"
cmake --build out/CueMigrationTests --config Debug
ctest --test-dir out/CueMigrationTests -C Debug --output-on-failure
```
