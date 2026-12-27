# M26-07　Cue.State の大量生成と参照追跡

2026-12-26。#281 の [分割返却試験](M26-07-GC-Disable.md) と同じスクリプトで、無効化の直前に集中する生成処理を調べた。ここでの State はスクリプトの参照型。Entity や描画オブジェクトを大量生成する試験は含まない。

## 実装

- [ManagedHeap](../../Engine/Source/CueRuntime/Public/CueRuntime/ManagedHeap.h) は所有元を Module 内で再発行しない 64 bit の Heap ID で識別する。個々の参照は ID・位置・世代を持ち、コピー時の弱参照カウント更新が不要になった。解決時は所有元・範囲・使用ビット・世代をチェックする。
- GC は次の 1 個を直接たどり、追加の枝だけ Page ごとの未走査ビットに積む。再帰や GC 中の追加確保はない。Slot に探索用ポインターを置く必要がなくなり、Windows x64 では 1 Slot が 88 B から 64 B になった。ページ内の要素数は 2 の累乗なので、4 KiB に入る State は 32 個から 64 個に増えた。
- [ManagedStateHeap](../../Engine/Source/CueRuntime/Public/CueRuntime/ManagedState.h) は確保した場所に直接 State を構築する。破棄処理のない型では空き位置をビットから決める。デストラクターを持つ型では引き続き到達しない値ごとに破棄する。
- 1 更新 1,024 ページ・約 1 ms の分割返却は維持した。ピークを下げるため、起動時の先行確保や空きページの長期保持は増やしていない。

### 互換性

C# の記述や公開 Script ABI はそのまま。適用にはゲームの再ビルドが必要。内部 C++ の `ManagedRef.owner` は番号に変更した。ヒープの寿命を監視するコードは `heap.lifetime()` を取り、その弱参照の `expired()` を調べる。個別の値の生存は引き続き `resolve` で確認する。ID は Module 内の実行中だけ有効で、DLL や再ロードをまたぐ参照や保存用の識別子には使えない。

## 実測条件

Windows x64、Ryzen 7 3700X、MSVC 19.52、Development、TracyX と Memory Activity 有効。比較前後の両方で分割返却を使用した。各方式で Play と Windows 製品 App を 4 回ずつ起動し、各起動で 12 サイクル実行した。合計 16 キャプチャ、各条件 48 標本。試行ごとに前後の順番を反転し、実行ファイルの SHA-256 も記録した。

- [Worker](../../Engine/Tests/Performance/ManagedDisable/Worker.cs.in) 512 本が 1 本あたり 512 個、合計 262,144 個の自己参照を作る。各 Worker は別に保持値を 1 個持つ。次の Tick で無効化し、10 Tick 後に再有効化する。各回で生存数と保持値 42 を確認した。
- Play は Editor と同じ PlayClient 経由で起動した Embedded CuePlayHost の子プロセスを測る。Editor の親 UI は含めない。App は静的登録・320 回描画・正常終了を検証した。
- 生成 Tick は TracyX の `ScriptSystem.DeactivateChanged` を含む更新の一つ前の `ScriptSystem.Update`。生成・参照設定・コールバック終了時の GC・通常の Script 更新を含む。フレーム全体の時間や GC 単体の停止時間とは異なる。p95 は昇順の第 46 位。

## Play と Windows 製品 App

比較用のゲーム DLL と App の PDB はどちらの版も参照できない状態に揃えた。値は変更前 → 変更後。

| 経路 | 生成 Tick の中央値 | p95 | 最大 | 16.67 ms 超過 |
| --- | ---: | ---: | ---: | ---: |
| Play | 16.717 → 8.221 ms | 17.705 → 9.345 ms | 18.700 → 9.558 ms | 25 → 0 / 48 |
| Windows App | 16.688 → 9.193 ms | 19.205 → 11.492 ms | 26.794 → 11.639 ms | 26 → 0 / 48 |

前の Tick の通常更新の中央値は Play 0.380 → 0.379 ms、App 0.366 → 0.380 ms。生成時に 60 FPS 相当の 1 フレーム分を超えた標本数はスクリプト更新だけの集計であり、描画を含むゲーム全体の FPS は評価していない。

| 経路 | 一時ページのピーク増分 | 生成前後の常駐量増分の中央値 | ピーク常駐量の中央値 | 回収に要した最長の更新回数 |
| --- | ---: | ---: | ---: | ---: |
| Play | 32 → 16 MiB | 30.89 → 15.87 MiB | 158.21 → 141.47 MiB | 8 → 4 |
| Windows App | 32 → 16 MiB | 30.71 → 16.18 MiB | 276.80 → 260.86 MiB | 8 → 3 |

- 実行中に確保する一時ページは 8,192 枚から 4,096 枚に減った。翌更新冒頭の返却後に残った増分の中央値は両経路とも 24 → 8 MiB。全標本で再有効化直前までに生成前の基準値に戻った。
- ページの増分は各 Tick の `memory_activity()`、プロセス常駐量は Windows の WorkingSetSize と 286 Tick までの PeakWorkingSetSize を使用した。TracyX の CueMem1 は常駐量の取得間隔が約 500 ms なので、短いピークの集計には使っていない。
- 無効化区間の最大は Play 0.766 → 0.825 ms、App 0.627 → 0.569 ms。無効化から再有効化直前までの 10 更新の最大は Play 1.773 → 2.005 ms、App 19.522 → 1.387 ms。Play は単発の最大が少し増えた。App の旧版で第 4 試行の 135 Tick からの期間にページ返却が 1 回だけ 19.164 ms かかった。OS による中断も含まれ、更新時間の上限を保証する結果ではない。

### 計測条件の切り分け

新しいバイナリだけに対応する PDB がビルド先に存在した試行では、App のピーク常駐量中央値が 277.54 → 326.38 MiB だった。初回生成前から約 64 MiB の差があり、生成時だけの増分は 30.63 → 16.11 MiB だった。中間版でも同じパスで実行ファイルだけを差し替え、TracyX 接続の有無にかかわらず起動時の差を確認した。

同じ最終バイナリのまま試験用 PDB を一時的に退避すると、初回生成直前の常駐量は両版とも約 242 MiB に揃った。上記はその条件で再計測した結果。PDB は終了後に復元し SHA-256 の一致を確認した。PDB を実際に読み込んだ処理の特定までは行っていない。

## 専用試験での内訳

[ManagedGcProbe](../../Engine/Tests/Performance/ManagedGcProbe.cpp) に処理別の TracyX Zone を追加した。各スクリプト相当の Heap で 512 個ずつ段階をまとめ、同一 Tick の 512 本分の時間を合計した。ウォームアップ後に各条件 12 回ずつ、4 プロセス分を集計。各列は中央値（ms）。参照を一時配列にまとめるなど実アプリとは処理順が異なるため、この内訳の合計を実アプリの更新時間には使わない。

| 処理 | 空きページなし・変更前 | 空きページなし・変更後 | 再利用・変更前 | 再利用・変更後 |
| --- | ---: | ---: | ---: | ---: |
| 必要なページを確保して State を構築 | 13.412 | 6.778 | 7.114 | 3.690 |
| 自己参照の代入 | 1.475 | 0.898 | 1.471 | 0.919 |
| ローカル参照のクリア | 1.244 | 0.204 | 1.242 | 0.204 |
| 到達判定と不要な値の破棄 | 1.163 | 0.042 | 1.154 | 0.042 |
| 空きページの全量返却（試験専用） | 4.672 | 2.220 | — | — |

最後の行はページ返却を切り分けるための同期処理。実アプリは引き続き分割返却する。生成の内訳はページ確保がある場合とない場合の対照比較であり、個別の割り当て呼び出しを直接計時した値ではない。

Page のビットだけで次の探索先を決める試作では長い参照鎖が遅くなったため、最初の 1 個を直接たどる方式を採用した。生存値 16,384 個の試験の更新中央値は 0.1241 → 0.1177 ms、GC の p95 は 0.1388 → 0.1313 ms。単発の更新最大は 0.300 → 0.378 ms だった。短命な 65,536 個を繰り返し作る Burst の更新中央値は 2.075 → 0.974 ms。全ケースで終了時の管理ページ残量 0 B と確保・解放回数の一致を確認した。

## 回帰確認

- [独立版のテスト](../../Engine/Source/CueRuntime/Tests/RuntimeTests.cpp) で、別 Heap の同一位置・同一世代、同じアドレスへの再構築、失効済み参照、複数ページにまたがる分岐・循環、非自明なデストラクターの回数、予算超過と再試行を確認した。
- [ScriptRuntimeTests](../../Engine/Tests/Script/ScriptRuntimeTests.cpp) の一括無効化は 2 本で返却上限を超えるよう、ページ数を従来と同じ 640 枚ずつに揃えた。シーン解放・削除・終了、再有効化時の値と生存を確認した。
- 独立版 CueRuntime、Compiler、移行例 References、Development の Script.Runtime・Play・Debug Play が合格した。
- 標準 Debug ビルドと回帰試験 13 件（Memory 3 件、ECS 1 件、Runtime 3 件、Script 4 件、Editor 2 件）が合格した。

## 再現手順

[前回の手順](M26-07-GC-Disable.md) で同じゲームを用意し、変更前後で DLL と App をそれぞれビルドする。比較用の各出力先には、ビルド済みの `App/` 一式、`Runtime/DisableGame.dll` を直下の `DisableGame.dll` として、`bin/Development/` の Play 起動に必要なファイルを `bin/` に配置する。

```powershell
$d = 'out/M26Bench/Create281'
$game = 'out/M26Bench/Disable281/Game'
$tools = @('--capture', 'out/m16-script-cpu/tools/capture/Release/tracy-capture.exe',
           '--export', 'out/m16-script-cpu/tools/csv/Release/tracy-csvexport.exe')
python -B Engine/Tests/Performance/MeasureScriptDisable.py capture --project $game --compare "$d/Baseline" "$d/Final" @tools --output "$d/Repeat" --repeat 4
python -B Engine/Tests/Performance/MeasureScriptDisable.py analyze --output "$d/Repeat" --repeat 4
python -B Engine/Tests/Performance/MeasureManagedGc.py --probe "$d/OriginalProbe.exe" "$d/FinalProbe.exe" @tools --output "$d/RepeatProbe" --repeat 4
```

専用試験は同じ `CueManagedGcProbe` を変更前後のヘッダーでビルドした。今回のローカル記録は `out/M26Bench/Create281/Matched` と `FinalProbePairs`。PDB 条件を揃える前の記録は `FinalPairs`。全体は `summary.csv`、生成イベントごとの内訳は `events.csv`、専用試験の各段階は各試行の `creation.csv` に保存した。
