# M26-05　CPU メモリの用途別予算と回収の検証（#279）

## 集計対象

同じ用途の Allocator は一つの `MemoryBudget` を共有する。Allocator の停止権限はそれぞれの所有者が持つ。
Editor、Play 子 Process、製品 App の集計は独立している。Host と DLL の境界に PMR の借用を渡さない。
`Cue.Memory` は用途を知らず、どの処理をどの予算に含めるかを `Cue.CpuMemory` と利用側で決める。

| 用途 | 今回の計上対象 | 返却の基準 |
| --- | --- | --- |
| World | 既定の World と ECS の PagePool、MicroArray など、World 所有の Allocator を使う領域 | 最後の Page、Buffer の返却。各 World の破棄後に残量を確認 |
| Asset | AssetPack と Windows の Project、製品 App の読み込み Buffer | 読込完了後の最終参照。取消要求だけでは返さない |
| Script | ScriptSystem の実行レコード配列と同期対象配列 | 実行レコードは System 破棄、同期対象は処理終了 |
| Render | 描画に渡す Batch、Light、可視候補、Group などの CPU 一時配列 | 記録や集計の終了 |
| Editor | 部分木の探索用配列、複製時の ID 対応表 | 編集処理終了 |
| Frame | World Query の対象、区間、Job 一覧と FrameGraph 構築時の作業配列 | Query の Job 完了後または Graph 構築終了 |
| Job | JobRecord と共有制御ブロック、依存関係の配列 | 依存配列は完了・中止時、制御ブロックは最終 Handle 解放時 |
| Profiler | 既定の Profiler が内部で確保する計測用 Buffer | Profiler の破棄 |

CPU の要求バイト数を計上する。プロセス全体の常駐量、CRT の管理費、未移行の標準コンテナやその要素が別途確保する文字列、
明示的な外部 Allocator、ゲーム DLL 内部、ImGui、Jolt などの確保は含まない。GPU Heap、Descriptor、転送中の Upload Buffer と
GPU Fence の寿命は引き続き RHI が管理する。CPU の一時領域には GPU や次フレームに渡す参照を残さない。

## 設定と読み方

- `set_cpu_memory_limit(use, bytes)` で Host の用途別の上限を指定する。既定は `size_t` の最大値。既に確保済みの領域と確保予約の合計を下回る変更は拒否し、元の上限を維持する。
- `create_cpu_allocator(use)` の Buffer と `cpu_memory_resource(use)` の PMR は同じ上限を消費する。上限を超える確保は Buffer では `MemoryAllocator.budget`、PMR では `std::bad_alloc` となる。再確保は新旧領域が同時に生存できる場合だけ行う。
- `CpuScratch` は既定で 4,096 B を借り、超過分は同じ用途から追加確保する。既定の再利用待ちは用途ごとに最大 2 枚。`configure_cpu_scratch(use, {0, 0})` は次の貸出から直接 PMR に切り替え、`configure_cpu_scratch(use, {})` で既定に戻る。
- `cpu_memory_statistics(use)` の `allocatedBytes` は再利用待ちの `retainedBytes` を含む。使用中の量は両者の差で確認する。確保処理中の `pendingBytes` は別に管理する。保持ページは `trim_cpu_memory(use)` で返す。貸出中のページは借用者が返却するまで有効。
- TracyX 接続中は `trace_frame_activity` から約 500 ms ごとに `CueCpuMem1` を出力する。列順はフレーム番号、用途名、確保中 B、再利用待ち B、ピーク B、確保回数、返却回数、再利用回数、予算超過回数、確保予約 B、上限 B。回数とピークは Host 起動後の累積値。既存の `CueMem1` の列は変更していない。

## 再現手順

Windows x64 の Development で `CUE_BUILD_PERFORMANCE_TOOLS=ON`、`CUE_ENABLE_TRACYX=ON`、`CUE_TRACYX_SOURCE_DIR` を有効な TracyX ソースに設定する。
下記は既に構成したビルドと TracyX のツールを用いた例。出力先は毎回新しいディレクトリを指定し、TCP 8086 をほかの計測に使わない。

```powershell
cmake --build out/M26Bench/Build --config Development --target CueCpuBudgetTimingProbe
pwsh -NoProfile -File scripts/MeasureCpuBudget.ps1 `
    -Probe out/M26Bench/Build/Engine/Tests/Development/CueCpuBudgetTimingProbe.exe `
    -Capture out/m16-script-cpu/tools/capture/Release/tracy-capture.exe `
    -CsvExport out/m16-script-cpu/tools/csv/Release/tracy-csvexport.exe `
    -OutputDirectory out/M26Bench/CpuRecheck
```

同じ実行ファイルで Frame の直接確保とページ再利用だけを切り替える。1,024 Entity の Transform を 4 Worker で毎回 X に 1 ずつ移動させ、
時間刻みは 16,666,667 ns、ウォームアップは 120 回、計測は 600 回。実時間の FPS 制限は設けない。
各試行で別 Process を起動し、各方式を 3 回ずつ、先に実行する方式を交互に入れ替える。
計測後に全 Entity の X が 720 であること、Frame 予算の返却漏れがないことを確認する。
`Results.csv` は試行別、`Combined.csv` は条件別の集計。TracyX の `CpuBudget.WorldUpdate` の Zone を 1 条件 1,800 件まとめ、
中央値は中央 2 件の平均、p95 は昇順の 1,710 件目を使う。画面描画や Play 全体の測定は含まない。

## 実測

AMD Ryzen 7 3700X、Windows x64、Development。2 セットとも同一条件で計測した。
ローカルの記録先は `out/M26Bench/CpuMeasurements` と `out/M26Bench/CpuIdleMeasurements`。

| セット | Frame の確保方式 | World 更新中央値 µs | p95 µs |
| --- | --- | ---: | ---: |
| 1 | 直接 PMR | 334.116 | 451.521 |
| 1 | ページ再利用 | 401.207 | 510.161 |
| 2 | 直接 PMR | 328.131 | 409.031 |
| 2 | ページ再利用 | 311.440 | 409.893 |

| 600 更新ごとの Frame 集計 | 確保回数 | ページ再利用回数 | ピーク B | 計測後の保持 B | trim 後 B |
| --- | ---: | ---: | ---: | ---: | ---: |
| 直接 PMR | 3,600 | 0 | 328 | 0 | 0 |
| ページ再利用 | 0 | 600 | 4,096 | 4,096 | 0 |

全 12 試行で各方式のメモリ集計は一致した。ピークにはウォームアップを含め、確保・再利用回数は計測中の増分だけを数えた。
ページ再利用では確保頻度が下がり、保持量は増えた。処理時間はセット間の差が大きく、短縮は確認できなかった。
比較対象は同じ予算管理下での二方式であり、旧バイナリとの性能差や全モジュールの使用量の差は測っていない。

## 回収の検証

- `Cue.Memory.CpuBudget` で共有上限、失敗時の元 Buffer の保全、別 Thread での最終返却、ページの保持・再利用と trim、並列 16 件の予約、World の生成・破棄 10 回を確認する。
- `Cue.Assets.ResourceManager` で Scene の読み込み完了を Gate で遅らせ、取消要求中の課金、再要求、Manager 停止後の参照、最終参照解除による回収を 3 回繰り返す。実際のディスク速度に依存しない試験である。
- `Cue.Editor.MemoryPlay` で WARP の EditorHost と別 Process の CuePlayHost を使い、Play 開始・停止を同一 Host で 2 回実行する。姿勢の変更と再開時の初期化を検査し、Host 破棄後に Editor プロセスの用途ごとの未返却量を確認する。子 Process の予算は別集計となる。

Development の `Cue.Editor.MemoryPlay` は 16.91 秒で成功した。Editor 側で使用した領域の内訳は次のとおり。

| 用途 | ピーク B | Host 破棄後の保持 B | trim 後 B |
| --- | ---: | ---: | ---: |
| World | 1,488 | 0 | 0 |
| Render | 4,224 | 4,096 | 0 |
| Frame | 33,280 | 4,096 | 0 |
| Profiler | 305,032 | 0 | 0 |

このシナリオで Asset、Script、Editor の編集一時領域、Job は Editor プロセスの集計に現れなかった。
各用途の検証には別途 `Cue.Assets.ResourceManager`、`Cue.Script.Runtime`、`Cue.Editor.Application`、`Cue.Jobs.System` を使う。
上の 4 件と `Cue.Memory.Allocator`、`Cue.Memory.PagePool`、`Cue.Memory.CpuBudget`、`Cue.Runtime.World`、
`Cue.Profiler.Core` も Development で成功した。Script の各試験と Job の各試験では、所有者を破棄するたびに
確保中と予約中が 0 B になった。Editor の編集処理後に残ったのは再利用ページだけで、trim 後は 0 B になった。
