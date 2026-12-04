# M16 現行 C++ スクリプトの CPU 計測

2026-12-03 04:10–04:11 JST に TracyX v1.1.0 で採取した。後続のスクリプト方式と比較するため、RotateCube の同じ更新を 1・100・1,000 個のスクリプトで実行した。

## 計測条件

| 項目 | 値 |
| --- | --- |
| CPU・OS | AMD Ryzen 7 3700X、8 コア・16 論理プロセッサー、Windows 26H2 build 26300.9974 |
| 電源設定 | Windows の「高パフォーマンス」。プロセス優先度と CPU アフィニティは既定値 |
| ビルド | Windows x64 の `Development`。MSVC 19.51.36263.0、Windows SDK 10.0.26100.0、CMake 4.2.3。CueEngine と Game DLL を同じ構成でビルド |
| CueEngine | `aa8d232bedd7947182d1db0d27e7bbe4d2d9f583` を基点とするローカル作業ツリー。未コミット変更を含む |
| スクリプト | 現行ネイティブ C++、Script ABI 6。`RotateCubeGame.dll` を Windows の Game Module Loader で読み込む |
| 計測器 | TracyX `tracyx-v1.1.0`、`4c7b9989d6f3952bd1d8ed050bdf4d82c94b5b77`。ローカルの `tracy-capture` と `tracy-csvexport -u` を使用 |
| シーン | `Samples/RotateCube/Content/Scenes/RotateCube.cuescene` の `Cube` を N 個複製し、元の Camera を 1 個保持。Cube ごとに `sample.RotateCube` を 1 つ有効化。初期姿勢とスクリプト設定は元の Cube と同じ |
| 更新処理 | 各 Cube の Y 軸回転を毎更新 `90 × delta_time_seconds()` 度進める。`World::update()` を一つのスレッドで連続実行するヘッドレス計測 |
| 固定時間差 | `16,666,667 ns`。各試行は起動と `start()` の後に 120 更新をウォームアップし、TracyX 接続後に 600 更新を計測 |
| 試行数 | 1・100・1,000 個の各条件を新しいプロセスで 3 回。計 9 キャプチャ |

スクリプト付きの Cube だけを複製し、比較ごとに同じ Object ID と Script Instance ID を生成する。各試行で最後の Cube の終点姿勢が、採取区間の 600 更新で 900 度進めたときの姿勢と一致することを確かめた。`start()` は今回の定常更新時間の集計外。

## 結果

単位は µs。各セルは 3 試行の全標本を合わせた **中央値 / p95**。`WorldUpdate`、`ScriptSystem.Update`、`DispatchUpdates` は 1 更新あたり、`UpdateCallback` はスクリプト 1 呼び出しあたり。

| スクリプト数 | `WorldUpdate` | `ScriptSystem.Update` | `DispatchUpdates` | `UpdateCallback` |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 3.306 / 5.055 | 2.866 / 4.409 | 1.323 / 1.875 | 1.272 / 1.725 |
| 100 | 195.590 / 242.318 | 182.090 / 225.289 | 98.824 / 120.759 | 0.891 / 1.152 |
| 1,000 | 3,034.430 / 3,520.189 | 2,904.112 / 3,379.384 | 1,377.522 / 1,586.950 | 0.902 / 1.132 |

`ScriptSystem.Update` の試行別中央値 / p95 は次のとおり。単位は µs。

| スクリプト数 | 試行 1 | 試行 2 | 試行 3 |
| ---: | ---: | ---: | ---: |
| 1 | 3.016 / 4.752 | 2.394 / 3.398 | 3.336 / 5.422 |
| 100 | 179.885 / 209.167 | 183.743 / 224.160 | 182.291 / 248.712 |
| 1,000 | 2,952.508 / 3,408.859 | 2,893.010 / 3,318.296 | 2,858.897 / 3,356.862 |

すべての試行で各更新区間を 600 件、`UpdateCallback` を `600 × スクリプト数` 件取得した。結果には TracyX を接続した状態での区間の経過時間を使用する。区間同士は入れ子で、OS の割り込みやスケジューリングによる待ち時間も値に含まれる。後続方式も同じ計測区間と採取条件で比較する。

### 区間の境界

| TracyX の Zone | 開始から終了まで |
| --- | --- |
| `ScriptProbe.WorldUpdate` | `World::update()` の入口から終了。World の処理と Transform の同期を含む |
| `ScriptSystem.Update` | `ScriptSystem::update()` の入口から終了。参照の後処理、割当の照合、更新呼び出しを含む |
| `ScriptSystem.DispatchUpdates` | 更新対象を走査するループ。対象インスタンスの検索、呼び出しコンテキストの設定と呼び出し結果の確認を含む |
| `Script.UpdateCallback` | Game Module の `api.update` の呼び出しから復帰。ABI アダプター、ユーザーの `update()`、その中で呼ぶ Transform API を含む |

## キャプチャと再現

今回の出力は `out/m16-script-cpu/Baseline/` に保存した。

- `summary.csv` に試行別・全標本の件数、最小、平均、中央値、p95、最大を ns で収録
- `manifest.json` に実行ファイル、元シーン、生成シーンの SHA-256 を記録
- `environment.json` に PC、ビルド、Git の情報と、計測したソースの SHA-256 を記録
- `scripts-<個数>-run-<試行>/` に実際の `scene.cuescene`、`cpu.tracy`、実行ログを保存

CueEngine のリポジトリルートから、空の計測用フォルダーへ既存の RotateCube を複写してビルドする。TracyX v1.1.0 の Source は `../TracyX` に配置する。

```powershell
. scripts/vcpkg_environment.ps1
$env:VCPKG_ROOT = get_vcpkg_root
$tracyRoot = (Resolve-Path ../TracyX).Path
$benchRoot = Join-Path (Get-Location) ('out/m16-script-cpu-' + (Get-Date -Format yyyyMMdd-HHmmss))
$gameRoot = Join-Path $benchRoot 'Game'
New-Item -ItemType Directory -Path $gameRoot | Out-Null
foreach ($item in 'RotateCube.cueproj', 'Source', 'Content')
{
    Copy-Item -LiteralPath (Join-Path 'Samples/RotateCube' $item) -Destination $gameRoot -Recurse
}

cmake --preset windows-vs2026 -B "$benchRoot/build" -DCUE_BUILD_PERFORMANCE_TOOLS=ON -DCUE_ENABLE_TRACYX=ON `
    "-DCUE_TRACYX_SOURCE_DIR=$tracyRoot" "-DCUE_GAME_PROJECT=$gameRoot/RotateCube.cueproj"
cmake --build "$benchRoot/build" --config Development --target CueNativeScriptTimingProbe Cue.GameProjectBuild

cmake -S "$tracyRoot/capture" -B "$benchRoot/capture" -G 'Visual Studio 18 2026' -A x64
cmake --build "$benchRoot/capture" --config Release --target tracy-capture
cmake -S "$tracyRoot/csvexport" -B "$benchRoot/csv" -G 'Visual Studio 18 2026' -A x64
cmake --build "$benchRoot/csv" --config Release --target tracy-csvexport

python -B Engine/Tests/Performance/MeasureNativeScriptCpu.py `
    --probe "$benchRoot/build/Engine/Tests/Development/CueNativeScriptTimingProbe.exe" `
    --module "$gameRoot/Build/Windows/x64/Development/Runtime/RotateCubeGame.dll" `
    --scene "$gameRoot/Content/Scenes/RotateCube.cuescene" `
    --capture "$benchRoot/capture/Release/tracy-capture.exe" `
    --export "$benchRoot/csv/Release/tracy-csvexport.exe" `
    --output "$benchRoot/results"
```
