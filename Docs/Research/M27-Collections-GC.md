# M27　ユーザー定義型の寿命と Script 計測

2026-12-28。#309、#310、#314 のうち、型の意味、GC と TracyX の再現条件を記録する。

## 所持品と参照

[Inventory.cs](../../Engine/Source/CueRuntime/Compiler/Tests/Inventory.cs) は C# のみで所持品を操作する。生成 C++ に対して Start、Update、無効化、再有効化、再度の Update、破棄の順で実行し、終了コード 0 を確認した。値型 InventorySlot は複写され、内部の参照型 InventoryItem は装備配列と辞書から同じ物を参照する。辞書を空にし装備を外した後も、List と struct を経由した循環は次の Update で有効だった。

[独立試験](../../Engine/Source/CueRuntime/Tests/ManagedCollectionTests.h) では、境界外の添字、重複キー、欠落キー、列挙中の変更、例外での離脱、世代の失効、無効化中の再入、予算を使い切って返却待ちのインスタンスを破棄する場合を検証した。Release の CueRuntime.Standalone が成功した。

- 各 Behaviour が所有する Heap の中でのみ参照を解決する。クラス・配列・List・Dictionary は型付き Handle を持ち、構造体はメンバーごとに値を複写する。
- 参照を変更したコールバックの最外周で最新のフィールドをマークする。ローカルはその時点でスコープを終えている。再入した場合、外側のローカルを保護するため途中では回収しない。
- 生存判定と到達不能な要素の破棄は同期。非再帰の追跡に既存のページ内ビットを再利用する。空きページの返却は M26 のページ・時間予算を共有する。GC 停止時間にハード上限はない。
- コレクションの要素領域とハッシュ表は同じ MemoryAllocator に課金する。文字列本体の外部確保、管理用の標準コンテナ、他モジュールは含めない。

## #310　M26 と同条件の比較

Windows x64、MSVC 19.52、C++20、/MD、/O2、TracyX のローカル接続。M26 の [ManagedGcProbe](../../Engine/Tests/Performance/ManagedGcProbe.cpp) のテスト条件、標本数と事前実行を維持し、従来の Cue.State と同じ double 1個と参照2本のユーザー型を同じ環境で交互に各6プロセス測定した。比較対象は現行ソースで共通のページ管理を使う2種類の型。過去の実行ファイルを再使用した比較ではない。計測用実行ファイルは共有 PDB の作成失敗を回避して MSVC で直接ビルドし、同じ2ターゲットが MSBuild Development でもビルドできることを別途確認した。

単位は µs、左が従来型、右がユーザー型。ピークは共有 MemoryBudget の値。多型を混在させた場合は最大型と識別子に応じてスロットが大きくなるため、同じ結果を保証しない。

| 負荷 | 標本／型 | 停止中央値 | p95 | 最大 | ピーク B（双方） |
| --- | ---: | ---: | ---: | ---: | ---: |
| Short、毎回 1,024 個 | 3,600 | 0.100 → 0.091 | 0.250 → 0.210 | 5.781 → 7.454 | 65,536 |
| Live、16,384 個を保持し 32 個回収 | 3,600 | 117.449 → 117.960 | 191.526 → 169.305 | 5,611.940 → 3,270.670 | 1,052,672 |
| Burst、毎回 65,536 個 | 360 | 7.234 → 8.966 | 14.016 → 15.579 | 133.989 → 151.382 | 4,194,304 |
| Sparse、大量破棄後に1個を保持 | 3,600 | 0.040 → 0.040 | 1.984 → 2.074 | 336.808 → 404.564 | 4,198,400 |
| Idle16、変更のない16回を合算 | 360 | 0.140 → 0.140 | 109.855 → 105.396 | 1,614.195 → 304.717 | 4,198,400 |
| Many、1,000インスタンス合算 | 1,800 | 42.268 → 43.807 | 59.210 → 81.562 | 2,033.377 → 593.337 | 4,096,000 |
| Disable、65,536 個の同期回収・返却 | 96 | 750.272 → 735.194 | 1,048.893 → 1,076.628 | 2,970.932 → 2,657.359 | 4,198,400 |

全7負荷で破棄後の予算は 0 B、確保・返却数が一致。プロセス全体のワーキングセット最大は 39,759,872 → 39,694,336 B。計測中はほかの開発作業もあり、最大値には OS による中断も含む。Burst の生成込み中央値は 1,143.209 → 1,435.063 µs。ユーザー型の生成を多用する場合は型ごとの構築コストも確認する。

512 インスタンスが各 512 個を一括回収する追加試験では、72回の合算値の中央値を段階別に計測した。

| 負荷 | 確保 µs | 参照設定 µs | 到達判定と破棄 µs | ページ返却 µs |
| --- | ---: | ---: | ---: | ---: |
| 毎回返却 | 10,054.19 → 10,253.71 | 1,042.14 → 1,010.76 | 73.67 → 65.57 | 3,375.36 → 3,178.59 |
| ページ再利用 | 5,414.31 → 5,626.51 | 1,024.57 → 1,006.64 | 66.99 → 66.95 | 0 → 0 |

## #314　スクリプト別の CPU、確保、GC

[ScriptDiagnostic.cs](../../Engine/Source/CueRuntime/Compiler/Tests/ScriptDiagnostic.cs) の範囲外アクセスを生成 C++ で再現し、Cue.Collection.index に続いて Read（8行）、Apply（12行）、Update（17行）の履歴を確認した。エンジン経由では失敗時に Object ID、Script 型 ID、Instance ID を追加する。ABI のメッセージは従来どおり終端を含む384バイトで、長い履歴は末尾が省略される。

[ScriptProfileProbe](../../Engine/Tests/Performance/ScriptProfileProbe.cpp) は生成コードの ScriptCallFrame と実際の TracyX 送信処理を使用する。1バッチで A と B を各100回実行し、毎回それぞれ 1,024 B と 2,048 B を配列用に新規確保する。最初のページは両方とも事前に確保する。各プロセスで120回、測定 ON と OFF の順を交互にして6プロセスで集計した。外枠のバッチ計測は双方で有効。これは生成コードの同期計測境界の負荷であり、ゲームの描画や DLL 起動は含めない。

| 項目 | 標本 | 中央値 µs | p95 µs |
| --- | ---: | ---: | ---: |
| A の Update | 72,000 | 0.501 | 0.962 |
| B の Update | 72,000 | 0.511 | 0.922 |
| A の GC | 72,000 | 0.151 | 0.311 |
| B の GC | 72,000 | 0.151 | 0.311 |
| 200 呼出、個別計測 OFF | 720 | 54.863 | 76.983 |
| 200 呼出、個別計測 ON | 720 | 141.098 | 239.485 |

計測ありの差は中央値の差で 1 呼び出しあたり約 0.431 µs。全標本で CPU 区間の Value は指定した確保バイト数と一致し、GC 区間の Value は回収した1個と一致した。GC は CPU 区間の内数。Script 内の private 補助メソッドに起因する確保は外側の実行単位に集約する。Profiler 無効の構成では Script ごとのフックを設定しない。

## 再実行

[前回の手順](M26-07-GC.md) と同じ CMake 設定で下記を実行する。出力先は毎回新規ディレクトリを指定する。今回のローカル記録は D ドライブの CueEngineArchive/M27-GC310 の Paired と Full314 に置いた。

```powershell
$tools = 'out/m16-script-cpu/tools'
$bin = 'out/M26Bench/Build/Engine/Tests/Development'
cmake --build out/M26Bench/Build --config Development --target CueManagedGcProbe CueManagedObjectProbe CueScriptProfileProbe
python -B Engine/Tests/Performance/MeasureManagedGc.py --probe "$bin/CueManagedGcProbe.exe" "$bin/CueManagedObjectProbe.exe" --capture "$tools/capture/Release/tracy-capture.exe" --export "$tools/csv/Release/tracy-csvexport.exe" --output out/M27Paired --repeat 6
python -B Engine/Tests/Performance/MeasureScriptProfile.py --probe "$bin/CueScriptProfileProbe.exe" --capture "$tools/capture/Release/tracy-capture.exe" --export "$tools/csv/Release/tracy-csvexport.exe" --output out/M27Profile --repeat 6
```
