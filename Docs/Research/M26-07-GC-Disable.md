# M26-07　大量のスクリプトの一括無効化とページ返却

この計測は 4 KiB に 32 個の State を格納した時点の記録。参照とメモリ配置の変更後は [大量生成の追試](M26-07-GC-Create.md) を参照する。

2026-12-26。#281 の [GC 単体負荷試験](M26-07-GC.md) に続き、Play と製品 App で検証した。

## 問題と変更

各インスタンスは OnDisable 終了時に自身の空きページを全て返していた。個別には少量でも、同じ更新で数百本を無効にするとページの解放が集中する。

- [ManagedStateHeap](../../Engine/Source/CueRuntime/Public/CueRuntime/ManagedState.h) は従来どおりコールバック最外周で生存判定と値の破棄を終える。OnDisable と購読の解除はその更新で完了する。
- 空いたページだけを [ManagedPageQueue](../../Engine/Source/CueRuntime/Public/CueRuntime/ManagedPageQueue.h) に予約する。1 Module の全インスタンスが、1 ScriptSystem.Update 当たり最大 1,024 ページ（4 MiB）と、最初の返却から約 1 ms の枠を共有する。最大 32 ページごとに時刻を確認する。1 回の解放中や OS の中断時には超過し得る。
- 残りは次の更新冒頭から所有スレッドで返す。全スクリプトの無効中も更新が続けば回収が進む。再有効化時は予約を外して再利用でき、破棄時は待ち行列に参照を残さない。破棄自体や通常の GC、ユーザー処理には上記の時間枠を適用しない。
- Script ABI 25 で更新開始通知を追加。旧 ABI には通知しない。分割返却を使うにはゲーム側も新しいコンパイラーと SDK で再ビルドする。

## 比較条件

Windows x64、Ryzen 7 3700X、MSVC 19.52、Development、TracyX と Memory Activity 有効。[試験プロジェクト](../../Engine/Tests/Performance/ManagedDisable) の 512 本の Worker がそれぞれ生存値を 1 個保持し、一時的な自己参照を 512 個ずつ生成する。合計 262,144 個を作った次の更新で全 Worker が自身のオブジェクトを無効化する。生成の負荷と返却の負荷を分けた。

- Play は CueEditor と同じ PlayClient で Embedded の CuePlayHost とゲーム DLL を起動した。計測対象は子プロセス。Editor の UI 操作や親プロセスは含まない。
- Windows 製品 App は静的登録したゲームで 320 回描画し、各起動の正常終了を確認した。両経路とも 75 Tick から 15 Tick 間隔で 12 回無効化し、それぞれ 10 Tick 後に再有効化した。各プロセスで無効化 6,144 回と初回を含む有効化 6,656 回を確認した。毎回、生存数 1 と保持値 42 を検査した。
- 比較は同じ最終バイナリを各条件 4 回ずつ、起動順を反転して実施した。計 16 キャプチャ、各条件 48 標本。試験用 NativeBase からキューを渡さず従来の全量同期返却を行う条件を Sync、標準の分割返却を Budget とした。環境変数による切り替えは試験専用で、製品の設定項目には加えていない。
- 以下は同一バイナリで返却方式だけを変えた比較。初期の変更前後の別バイナリでの試験は末尾に記載した。

## TracyX の結果

各列は同期返却 → 分割返却。単位は ms。p95 は昇順 48 件の第 46 位。

| 経路 | 無効化の中央値 | 無効化の p95 | 無効化の最大 | 当該 Update の最大 | 回収期間を含む Update の最大 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Play | 4.755 → 0.373 | 5.531 → 0.677 | 6.180 → 0.778 | 6.773 → 2.012 | 6.773 → 2.783 |
| Windows App | 5.060 → 0.414 | 5.637 → 0.533 | 5.850 → 0.757 | 6.728 → 1.646 | 6.728 → 1.743 |

無効化は `ScriptSystem.DeactivateChanged` の経過時間。無効化対象の確認やコールバックを含む。各 Worker からの要求や他の処理も含む `ScriptSystem.Update` を別集計し、無効化した更新から再有効化直前まで 10 回の最長値も調べた。ゲーム全体のフレーム間隔や GC だけの停止を表す値ではない。分割後の `ScriptSystem.ReturnPages` 1 回の最大は Play 1.691 ms、App 1.194 ms。後続の返却時間の合計は各期間の中央値で 5.029 ms と 4.663 ms あり、負荷を複数回に分けている。

## メモリ

| 経路 | 一時ページの最大増分 | 翌更新の残り（中央値） | 元に戻るまでの最長 | プロセスのピーク常駐量（4 起動の中央値） |
| --- | ---: | ---: | ---: | ---: |
| Play | 32 → 32 MiB | 0 → 24 MiB | 翌更新まで → 10 更新 | 166.15 → 166.24 MiB |
| Windows App | 32 → 32 MiB | 0 → 24 MiB | 翌更新まで → 8 更新 | 343.30 → 343.15 MiB |

- 生成前と各 Tick の Driver 実行時の `memory_activity()` 保持量を比較した。翌更新の値にはその冒頭の返却も含む。分割後の翌更新の最大残量は Play 26.125 MiB、App 24.188 MiB。96 件全てで再有効化を行う直前までに差分は 0 バイトとなった。更新を停止している間や、再有効化がこれより早い場合は長く保持する可能性がある。
- TracyX の CueMem1 はプロセスの常駐量を約 500 ms ごとに取得するため、短いピークを見逃す。標本の最大値の中央値は Play 136.07 → 145.86 MiB、App 314.47 → 327.46 MiB。表のピークは同時に記録した Windows の PeakWorkingSetSize（286 Tick 時点まで）を用いた。4 起動中の最大は Play 166.55 → 166.69 MiB、App 374.71 → 343.48 MiB。プロセス全体の変動を GC による削減とは判断しない。

## 採用前の切り分け

- 初回は生成と無効化を同じ Tick で実施した。旧実装とページ数制限版で無効化最大は Play 6.041 → 0.628 ms、App 9.996 → 0.593 ms。生成を含む Update の最大は Play 24.226 → 32.065 ms、App 31.457 → 20.979 ms だった。大量生成自体の負荷は別途残る。
- 生成を 1 Tick 前に分け、返却ページ数だけ制限した試験では Play の返却 1 回に最大 7.296 ms かかった。10 更新内の最大が 7.182 → 8.100 ms になったため、時間枠も導入して上の最終試験を行った。

## 再計測

[計測スクリプト](../../Engine/Tests/Performance/MeasureScriptDisable.py) は新規の試験用フォルダを使う。以下では通常のビルドと別に、Windows の vcpkg とローカルの TracyX が利用できる環境を想定する。

```powershell
$root = 'out/M26Bench/RepeatDisable'
$tool = 'Engine/Tests/Performance/MeasureScriptDisable.py'
python -B $tool prepare --project "$root/Game"
$project = (Resolve-Path "$root/Game/Disable.cueproj").Path
cmake --preset windows-vs2026 -B "$root/Build" "-DCUE_GAME_PROJECT=$project" -DBUILD_TESTING=ON -DCUE_BUILD_PERFORMANCE_TOOLS=ON -DCUE_ENABLE_TRACYX=ON -DCUE_ENABLE_MEMORY_ACTIVITY=ON "-DCUE_TRACYX_SOURCE_DIR=$((Resolve-Path ../TracyX).Path)"
cmake --build "$root/Build" --config Development --target DisableGame DisablePlay CuePlayHost Cue.GameAppPackage
python -B $tool capture --project "$root/Game" --build "$root/Build" --capture out/m16-script-cpu/tools/capture/Release/tracy-capture.exe --export out/m16-script-cpu/tools/csv/Release/tracy-csvexport.exe --output "$root/Trials" --repeat 4
python -B $tool analyze --output "$root/Trials" --repeat 4
```

今回の記録はローカルの `out/M26Bench/Disable281/TimedPairs` に保存した。各起動の `disable.tracy`、`timing.csv`、`messages.csv`、`memory.csv` と全体の `events.csv`、`summary.csv` がある。recovered は初めて基準に戻った観測位置で、11 は 10 更新内の復帰を確認できなかった場合を表す。
