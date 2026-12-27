# M27-14 Script の実行リストと更新コスト

[Issue #315](https://github.com/tochouseito/CueEngine/issues/315) の比較。2026-12-28、Windows x64、AMD Ryzen 7 3700X、Development、TracyX 有効、Script ABI 29。比較対象は同じ Probe と RotateCubeGame.dll を使用し、再構築の有無だけを切り替えた。旧リビジョンとの比較や、描画を含むフレーム時間の評価は含まない。

## 方法

- RotateCube の Cube を 1,000 個複製し、Camera を 1 個置く。疎な配置は先頭 100 個、密な配置は全 1,000 個に同じ Script を割り当てる。各配置で強制再構築と再利用の Scene SHA-256 が一致した。
- World と実 Game DLL を固定刻み 16,666,667 ns で実行。120 Tick のウォームアップ後に TracyX を接続し、600 Tick × 3 回を条件別に記録した。CPU 時間は `ScriptSystem.Update` の 1,800 標本をまとめて分位点を求めた。各回、最後に Script を付けた Cube の回転変化と全 Zone の件数を検証した。
- `--rebuild` は毎 Tick の開始前に `invalidate_schedule()` を呼ぶ。通常経路は Entity の世代・順序、不変の割当配列、有効状態の変化を点検し、変更時だけ型解決と実行リスト構築を行う。測定中の Scene は固定。

## 検討範囲

- 名前検索は `World::find` に集約する。Scene Instance 内の同名をエラーとして扱い、破棄予約や同じスロットの再利用も反映する必要がある。今回の負荷は名前検索を繰り返さないため、Script 側に別の索引は追加していない。索引を検証する場合は World の生成・破棄と同じ境界で管理し、検索回数と索引更新時間を別々に測る。
- 入力は Host が Tick ごとの値を持ち、生成コードはコールバック内の初回照会で値を取得して共有する。オブジェクトをまたぐキャッシュは入力の消費、再割り当て、リセットの反映に注意が必要となる。
- Transform は先行 Script による変更を同じ Tick の後続から参照するため、書き戻しの遅延は行わない。相対変更用の `change_transform` を維持する。ABI 呼び出しについては生成型のコールバックマスクにより、未実装の更新への配送を省く。

## 結果

| 配置 | 経路 | CPU 中央値 (µs) | CPU p95 (µs) | Update 呼出数 (3 回計) | 再構築 / 600 Tick | PMR 確保 / 600 Tick | PMR 終了時 / ピーク (B) |
|---|---|---:|---:|---:|---:|---:|---:|
| 疎 | 毎回再構築 | 232.773 | 406.770 | 180,000 | 600 | 600 | 41,168 / 73,168 |
| 疎 | 再利用 | 130.403 | 189.593 | 180,000 | 0 | 0 | 24,368 / 45,800 |
| 密 | 毎回再構築 | 2,176.263 | 3,436.669 | 1,800,000 | 600 | 600 | 395,168 / 715,168 |
| 密 | 再利用 | 1,276.638 | 1,604.709 | 1,800,000 | 0 | 0 | 227,168 / 389,200 |

Update 呼出数は `Script.UpdateCallback` の件数。PMR は `CpuMemoryUse::Script` のみで、確保回数は計測区間の増分、ピークはプロセス開始以降の最大値。各条件の 3 回で同じ値だった。標準コンテナなど別経路の確保、GC、TracyX 自体の確保はこの回数に含まない。実行順を固定して採取したため外部負荷の影響を受けうる。構成変更の多い Scene では再利用できる回数が減る。

## 再現

Development で `CUE_ENABLE_TRACYX=ON` の `CueNativeScriptTimingProbe` と同構成の RotateCubeGame.dll を作る。次の例のパスをビルド先に合わせ、`--layout` に `sparse` または `dense`、比較用には追加で `--rebuild` を指定する。条件ごとに未使用の出力先を指定する。

```powershell
python -B Engine/Tests/Performance/MeasureNativeScriptCpu.py `
  --probe out/M26Bench/Build/Engine/Tests/Development/CueNativeScriptTimingProbe.exe `
  --module out/M27Bench/Game/Build/Windows/x64/Development/Runtime/RotateCubeGame.dll `
  --scene out/M27Bench/Game/Content/Scenes/RotateCube.cuescene `
  --capture out/m16-script-cpu/tools/capture/Release/tracy-capture.exe `
  --export out/m16-script-cpu/tools/csv/Release/tracy-csvexport.exe `
  --layout sparse --output out/M27Bench/sparse-example
```

各条件の `summary.csv` の pooled 行、`manifest.json` の script_memory と生成 Scene のハッシュを参照する。今回の Probe の SHA-256 は `9680817c6b9e4a63605f681cf97ed663ae997eec4dc9bbdec77cba8f1a54784e`、Game DLL は `4ce265847bfd7782aeb025e0a53904a5f187dd053f0ca7eac7b2cffdba9fa5ec`。

## M27-15 設定解決の並列実行

[Issue #316](https://github.com/tochouseito/CueEngine/issues/316) では実行リストを再構築する際の型に応じた保存値の検証・既定値補完だけを Job System に渡せる。上の測定は逐次実行で、並列化による性能差を示すものではない。

- 既定の `SceneLoadingConfig::parallelScriptBindings` は `false`。有効にするときは `jobs` に Session の停止まで生存する JobSystem を渡す。Worker がなければ既存の逐次経路を使う。`ScriptSystem::create` を直接使う場合は末尾の `a_bindingJobs` で同様に指定できる。
- Owner は ECS の走査を終え、不変の設定と型定義を保持する。[ScriptBindingJob](../../Engine/Source/ScriptRuntime/Public/ScriptRuntime/ScriptJobs.h) に読み取りと書き込みの開始位置、件数、先行宣言の添字を指定する。入力の共有は許可する。出力は入力と同じ個数で、各要素の書き手は一つに限る。範囲外、出力の重複や不足、自己参照や前方依存は投入前に拒否する。
- Worker が参照できるのは宣言済みの入力と専用の出力だけ。投入や解決の失敗時も、全ての投入済み Job を回収してから制御を返す。Job 内からの再入は拒否する。成功後は Owner が元の割当順で結果を適用する。World 操作、DLL 呼び出し、購読、GC、モジュール交換は Worker に渡さない。
- `Cue.Script.Runtime` で逐次実行と 2 Worker の結果、同一型の二通りの割当順、再構築時の Start 重複、共通入力、複数の先行依存、競合・循環・範囲外・不完全な出力、未登録型、再入、停止後の拒否、途中でキューが満杯になる場合を検証する。
