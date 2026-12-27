# 手動性能調査 Tool

通常の Runtime / Host は Profiler の統計と汎用 Trace だけを提供する。特定の仮説を試す条件分岐を本体へ常設せず、この Directory の Tool と調査専用 Branch で比較する。

## Build

CueRuntime の GC は [負荷試験の手順と結果](../../../Docs/Research/M26-07-GC.md) を参照する。
512 本を同時に無効化する試験は [Play と製品 App の計測手順・結果](../../../Docs/Research/M26-07-GC-Disable.md) と [MeasureScriptDisable.py](MeasureScriptDisable.py) を参照する。
一括生成の負荷や参照設定と回収の内訳は [大量生成の計測結果と前後比較の手順](../../../Docs/Research/M26-07-GC-Create.md) を参照する。

`CUE_BUILD_PERFORMANCE_TOOLS` は既定で `OFF`。`BUILD_TESTING=ON` の構成で明示的に有効にすると手動 Tool の Target を追加する。通常の単体 Test と Profiler Test はこの Option に依存しない。

```powershell
. scripts/vcpkg_environment.ps1
$env:VCPKG_ROOT = get_vcpkg_root
cmake --preset windows-vs2026 -DCUE_BUILD_PERFORMANCE_TOOLS=ON -DCUE_ENABLE_TIMING_TRACE=ON
cmake --build --preset windows-vs2026-development --target CueSpikeTimingProbe CueSpikeEtwExport CueM09FramePacingProbe CueFrameControllerTimingProbe CueImGuiDescriptorLookupProbe
```

出力先は従来と同じ `out/build/windows-vs2026/Engine/Tests/<Configuration>/`。CMake Cache の変更だけでは過去の実行 File や配置済み Shader は削除されず、Binary も再 Build されない。残っている File の存在だけで現在の構成を判定せず、Build の Option と Source / Binary Hash を確認する。

| Target | 用途 |
|---|---|
| `CueSpikeTimingProbe` | 通常 UI / GPU / Present の詳細記録。詳細 Trace ON が必要 |
| `CueSpikeEtwExport` | 保存済み ETL の検証・抽出 |
| `CueM09FramePacingProbe` | Frame Pacing の比較 |
| `CueFrameControllerTimingProbe` | CPU FrameController の比較 |
| `CueImGuiDescriptorLookupProbe` | Descriptor 検索の単独マイクロベンチマーク |
| `CueWorldQueryTimingProbe` | MicroArray を使う ECS の全 Slot 走査・索引 Query、直列・JobSystem の比較（Windows） |
| `CueWorldQueryVectorTimingProbe` | 同じ計測用 Component を連続配列に置いた比較基準（Windows） |
| `CueRenderOptimizationProbe` | 同じ Scene と Camera 経路で描画最適化を比較（Windows） |

`CueWorldQueryTimingProbe --transform` は、実際の `TransformComponent` の更新と描画用 Snapshot の抽出を計測する。このモードの格納方式は別々の Build Directory で `CUE_ENABLE_TRANSFORM_MICRO_ARRAY` を切り替えて比較する。

長時間の性能比較は CTest に登録しない。必要な実機操作は実行前に確認する。`scripts/capture_spike_etw.ps1` などの既存 Script は同じ実行 File 配置を参照できる。

ECS の計測条件、実行コマンドと結果は [M14 ECS 物量テスト](../../../Docs/Research/M14-Ecs-Benchmark.md) に記録する。

## TracyX で開発用 App を計測する

TracyX の `tracyx-v1.1.0` を別の作業フォルダに用意する。Viewer と Agent は対象 App と別々に起動する。

```powershell
. scripts/vcpkg_environment.ps1
$env:VCPKG_ROOT = get_vcpkg_root
$tracySource = (Resolve-Path ../TracyX).Path
$gameProject = (Resolve-Path Samples/RotateCube/RotateCube.cueproj).Path
cmake --preset windows-vs2026 -DCUE_ENABLE_TRACYX=ON "-DCUE_TRACYX_SOURCE_DIR=$tracySource" "-DCUE_GAME_PROJECT=$gameProject"
cmake --build --preset windows-vs2026-development --target Cue.GameAppPackage CueEditorHost CuePlayHost
```

1. `Build/Windows/x64/Development/App` のゲームを起動する。埋め込み Play で Script を見たい場合は `CuePlayHost.exe` を、SceneView の描画や Present を見たい場合は `CueEditorHost.exe` を対象にする。
2. OS が選んだ TCP ポートを、対象の PID に対する `Get-NetTCPConnection -State Listen -OwningProcess <PID>` で確認する。ローカルで空いていれば通常は 8086 になる。
3. 外部イベントも計測する場合は先に `TracyXAgent.exe <PID> <保存先>` を起動する。Viewer で `127.0.0.1` と手順 2 のポートへ接続する。CPU 区間だけなら Viewer で直接接続できる。

Tracy の Frame 境界は Render 開始時に記録する。表示上の Frame 1 は FrameController の Frame 0 に対応する。
GPU Pass の完了後に、提出時の Frame 番号と時間を Tracy の Messages に記録する。Viewer の Frame バーからフレームを選ぶと、`Frame Details` で CPU 区間と GPU Pass を確認できる。Agent と PresentMon Service を起動していれば、同じ番号の表示結果も確認できる。
Tracy が接続中なら、終了時に提出済みの描画枠から最後の GPU 標本も回収する。

`CUE_ENABLE_TRACYX` は Debug と Development の計測を有効にする。Editor Play には上記でビルドした Editor と PlayHost を使う。
開発用 App の生成は、上記の CMake 設定を持つビルドフォルダから実行する。

CPU 区間とフレーム別の GPU Pass 時間を確認するときは、`CUE_ENABLE_TRACYX=ON` と `CUE_ENABLE_TIMING_TRACE=OFF` を使う。両方を有効にして Sink を登録すると、同じ区間を両方に配送する。Spike 調査で GPU の生 Tick、Queue の提出・校正、CPU の Thread Cycle と処理結果が必要な場合は、詳細 Trace を有効にして `CueSpikeTimingProbe` で採取する。CSV は調査 Tool が記録停止後に保存する。

#167 の確認では RotateCube の Development App を WARP で 480 フレーム描画した。TracyX の CSV で `DXGI.Present` の CPU 区間と GPU Pass の番号が Frame 1 から 480 まで一致し、最後の Frame に 9 件の GPU Pass があった。比較した Release App は同じ CMake 設定でも `Cue.TracyXClient` をリンクせず、120 フレームの回転と正常終了を確認した。この検証の Present は DXGI 呼出区間を指す。

## 描画最適化の比較

`CUE_BUILD_PERFORMANCE_TOOLS=ON`、`CUE_ENABLE_TRACYX=ON` で Configure し、Development の `CueRenderOptimizationProbe` を Build する。比較対象 Project の Content Root に `Scenes/<名前>.cuescene` と、参照する Mesh・Material・Texture が必要。

```powershell
python Engine/Tests/Performance/MeasureRenderOptimization.py `
    --probe out/build/windows-vs2026/Engine/Tests/Development/CueRenderOptimizationProbe.exe `
    --project <project.cueproj> --capture <tracy-capture.exe> --export <tracy-csvexport.exe> `
    --output out/render-comparison --scenes BistroExterior Bunny Dragon --profiles off cpu section
```

1280×720、120 FPS 上限、初回 90 Frame を除外する。各試行の `.tracy`、メッセージ、GPU Adapter、入力のハッシュと Frame 番号で集計した `summary.json` が出力される。 `delta`、`cpu-indirect`、`lod`、`occlusion`、`clustered` は各機能だけを切り替える。2 View の切り替えは `switch` を使う。Bistro Exterior の照明方式を測るときは、両方の試行で同じ `--lights` を指定する。

`--refresh-snapshot` を指定すると、毎回 Editor の World から描画用 Snapshot を作り、対象 Object 数と抽出時間を記録する。元の FBX ノードを編集できる場面と、静的な Part にまとめた場面を比較するときは、両方の Project で同名の `BistroExterior.cuescene` を指定して同じカメラ経路を使う。

## 通常構成へ戻す

```powershell
cmake --preset windows-vs2026 -DCUE_BUILD_PERFORMANCE_TOOLS=OFF -DCUE_ENABLE_TIMING_TRACE=OFF -DCUE_ENABLE_TRACYX=OFF
pwsh -NoProfile -File scripts/codex_build.ps1
```

基本の 120 標本統計・GPU Query・入力遅延の集計は維持する。`CUE_ENABLE_TIMING_TRACE` は詳細 Trace の記録だけを切り替える。

## 再調査の進め方

1. 現在の通常コードを基準に調査 Branch / Worktree を用意する
2. Tool から変えられる条件は Tool 側で指定する。本体内部を変える比較は調査 Branch に限定する
3. 基準 Commit、実験 Commit、Build Option、実行 File Hash、実行引数、Size / 前面状態、全標本・欠落件数を保存する
4. 同じ条件の対照試行で比較し、通常機能として採用する変更だけを統合する
5. 試行終了後も調査結果と復元元の Commit を残す

旧実験は [Legacy](Legacy/README.md)、過去の調査結果は `Docs/Research/` を参照する。
