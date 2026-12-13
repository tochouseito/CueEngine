# M14 ECS 物量テスト

[#188](https://github.com/tochouseito/CueEngine/issues/188) の比較手順と測定結果。

## 測定方法

- Query は同じ `World` と Callback を使う。各方式は実際に確認した候補 Slot 数を CSV に出す。密な構成では現行 Query が全 Slot 走査に戻る。
- Update は読み取り用 Component を共有し、別々の Component に書く 2 System を実行する。同じ World の値を初期値に戻して、直列、1 Worker、4 Worker を比較する。時間には候補収集、Job の発行・完了待ち、World の確定処理を含む。
- 配置の比較は 1,048,607 個の 32 bit 値を同じ順序で更新する。連続配列と、`PagePool` から借りた 4 KiB Page の試作を使う。確保・返却、Entity 検索、構造変更は測定区間の外に置く。製品 ECS の MicroArray は [#159](https://github.com/tochouseito/CueEngine/issues/159) の範囲。
- Seed は `188`。`std::mt19937` で同一ビルド内の Entity への配置を再現する。各方式は 30 回のウォームアップ後に 120 回を採取する。記録と CSV 出力は計時区間の外で行う。`Profiler` から平均、p95、最大値を取得する。
- 全 Slot と索引は Callback 件数と順序付きチェックサムを各回で照合する。Update は全 Entity の更新値を計算済みの期待値と突き合わせ、直列と各 Worker 構成を要素単位で照合する。配置の比較も全値を照合する。

## 再計測

```powershell
. scripts/vcpkg_environment.ps1
$env:VCPKG_ROOT = get_vcpkg_root
$tracyRoot = 'C:/Users/sinse/source/repos/TracyX'
cmake --preset windows-vs2026 -B out/q188 -DCUE_BUILD_PERFORMANCE_TOOLS=ON `
    -DCUE_ENABLE_TRACYX=ON "-DCUE_TRACYX_SOURCE_DIR=$tracyRoot"
cmake --build out/q188 --config Development --target CueWorldQueryTimingProbe
$probe = 'out/q188/Engine/Tests/Development/CueWorldQueryTimingProbe.exe'
& $probe > out/q188/ecs.csv
if ($LASTEXITCODE -ne 0) { throw 'ECS benchmark failed' }
```

詳細計測では `& $probe --tracy` を起動し、標準エラーに `READY` が出たら 25 秒以内に TracyX Viewer または `tracy-capture` を同じ PC から接続する。手元で `tracy-capture` と `tracy-csvexport` を使う例。

```powershell
tracy-capture -o out/q188/ecs.tracy -a 127.0.0.1 -p 8086 -s 60
tracy-csvexport -u out/q188/ecs.tracy > out/q188/ecs-zones.csv
```

Trace 中は各採取区間に方式名を付ける。速度比較には、`--tracy` を付けずに採取した CSV を使う。

## 実測結果（2026-12-03）

- AMD Ryzen 7 3700X（8 Core / 16 Logical Processor）、Windows x64 Build 26300、MSVC 19.51.36263、Development。
- CueEngine `aa8d232` を基点とした作業ツリーを使用。TracyX `4c7b9989` を組み込んだ同一実行ファイルで、Capture なしの測定を 3 プロセスで順に実行した。
- 表は各実行で得た平均と p95 のそれぞれの中央値で、単位は ms。CSV に記録した最大値と各実行の分布は `out/q188/verified/ecs-1.csv` から `ecs-3.csv` に保存した。

### Query

| Entity | 対象 | 候補 Slot 数（全走査 → 索引） | 全走査 平均 / p95 | 索引 平均 / p95 | 高速化倍率 |
|---:|---:|---:|---:|---:|---:|
| 8,192 | 82 | 8,192 → 82 | 0.2180 / 0.2422 | 0.0035 / 0.0040 | 62.82× |
| 8,192 | 819 | 8,192 → 819 | 0.2279 / 0.2700 | 0.0346 / 0.0362 | 6.58× |
| 8,192 | 7,373 | 8,192 → 8,192 | 0.2838 / 0.3303 | 0.2839 / 0.3181 | 1.00× |
| 65,536 | 6,554 | 65,536 → 6,554 | 1.8925 / 2.1322 | 0.3226 / 0.5725 | 5.87× |
| 65,536 | 58,982 | 65,536 → 65,536 | 2.3513 / 2.6333 | 2.3140 / 2.6072 | 1.02× |

対象が約 1% または 10% のとき、索引が候補を絞った。約 90% では全 Slot 走査へ切り替わり、測定値も近かった。倍率は Query 単体の経過時間から求めた。

### World Update

| Entity | 対象 | 直列 平均 / p95 | 1 Worker 平均 / p95 | 4 Worker 平均 / p95 | 4 Worker の速度比 | 4 Worker の並列効率 |
|---:|---:|---:|---:|---:|---:|---:|
| 8,192 | 82 | 0.0089 / 0.0092 | 0.1097 / 0.1598 | 0.0637 / 0.1063 | 0.14× | 3.5% |
| 8,192 | 819 | 0.0811 / 0.0850 | 0.2442 / 0.3385 | 0.1810 / 0.2498 | 0.45× | 11.2% |
| 8,192 | 7,373 | 0.6278 / 0.7028 | 1.0532 / 1.4606 | 0.9125 / 1.0950 | 0.69× | 17.2% |
| 65,536 | 6,554 | 0.7484 / 1.0540 | 1.6408 / 3.0852 | 1.3595 / 2.1858 | 0.55× | 13.8% |
| 65,536 | 58,982 | 5.5256 / 6.0595 | 9.0857 / 9.8680 | 8.4951 / 9.4093 | 0.65× | 16.3% |

速度比は「直列時間 ÷ 4 Worker 時間」、並列効率は速度比を 4 で割った値。Update の CSV の `visits` はクエリ対象数 × System 数で、全件更新の結果照合で裏付けた。4 Worker は 1 Worker より速かったが、この軽量演算の範囲では、発行・完了待ちを含む Update 全体では直列が速かった。1 Entity 当たりの処理が重い場合の分岐点は未測定。

### データ配置

| 配置 | 平均 / p95（ms） |
|---|---:|
| 連続配列 | 2.6734 / 2.8365 |
| `PagePool` によるページ配置試作 | 2.7304 / 2.9275 |

この連続更新ではページ配置試作の平均は約 2.1%長く、明確な高速化は確認できなかった。製品 ECS に組み込んだ場合の参照、挿入・削除、ページの再利用コストは #159 の実装後に比較する。

## 動作確認

- Windows x64 の通常 Debug ビルドと、TracyX 有効の Development ビルドを確認した。Debug の ECS、Job System、Profiler、Prefab、統合サンプルの関連テスト 10 件が通過した。
- 3 回の計測で Query の順序、全 Entity の直列・並列更新結果、ページ試作の全値が一致した。
- TracyX では 7 種類、合計 3,240 区間を採取し、CSV Export で方式名・Worker 数・区間数を確認した。Trace は `out/q188/trace-final/ecs.tracy`、区間 CSV は同じフォルダの `ecs-zones.csv` に保存した。

## #159 実装後の再比較

World は自身の `MemoryAllocator` を ECS へ貸与する。ECS の型別 Pool は `MicroArray` のページを保持し、終了時は System 停止 → Component と Page の破棄 → Allocator の破棄の順に処理する。単体の `ECSManager` はページを使う型が最初に登録されたときに Allocator を作る。単一格納の `TransformComponent` を最初の適用先にした。Multi Component、Staging、Entity の対応表、Component 内部の可変長データは従来の格納方式を使う。

`MicroArray` は構築済みの要素をページ追加時に移動しない。ECS は削除時に末尾要素を空いた位置へ移すため、借用ポインタは構造変更をまたがず、Entity Handle から再取得する。ページ追加または要素構築に失敗したとき、未構築の要素を ECS の添字に公開しない。空ページは型別 Pool に返却し、最大2ページを次の追加に再利用できる。

同じソース・コンパイラ・Entity配置・演算で比較するため、再比較では `CueWorldQueryVectorTimingProbe` と `CueWorldQueryTimingProbe` をビルドする。両方とも新しいWorldと同じSystemを使用し、計測用の `State<0>`・`State<1>`・`Selection` の格納だけを切り替える。計測用Componentは実際のECS `ComponentPool` を通る。表の性能値は合成シーンの結果で、実ゲームの `TransformComponent` や描画の性能値は別になる。

```powershell
. scripts/vcpkg_environment.ps1
$env:VCPKG_ROOT = get_vcpkg_root
$tracyRoot = 'C:/Users/sinse/source/repos/TracyX'
cmake --preset windows-vs2026 -B out/q159 -DCUE_BUILD_PERFORMANCE_TOOLS=ON `
    -DCUE_ENABLE_TRACYX=ON "-DCUE_TRACYX_SOURCE_DIR=$tracyRoot"
cmake --build out/q159 --config Development --target CueWorldQueryTimingProbe CueWorldQueryVectorTimingProbe
$probes = 'out/q159/Engine/Tests/Development'
& "$probes/CueWorldQueryVectorTimingProbe.exe" > out/q159/vector.csv
if ($LASTEXITCODE -ne 0) { throw 'Vector benchmark failed' }
& "$probes/CueWorldQueryTimingProbe.exe" > out/q159/microarray.csv
if ($LASTEXITCODE -ne 0) { throw 'MicroArray benchmark failed' }
```

### A/B 計測結果（2026-12-03）

Ryzen 7 3700X、Windows x64、MSVC 19.51.36263、Development、Seed 188。各実行は 30 回のウォームアップと 120 回の採取で、Vector と MicroArray をそれぞれ 3 回、実行順を交互にして測った。表は各実行の平均の中央値（ms）で、表記は Vector → MicroArray。全ケースで候補数・訪問数・World の更新結果が一致した。平均・p95・最大値の全データは `out/q159/results/Vector-1.csv` および `out/q159/results/MicroArray-1.csv` から各 3 ファイルに保存した。

| Entity | 対象 | 索引経路の候補 | 全 Slot | 索引Query | 直列Update | 1 Worker | 4 Worker |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 8,192 | 82 | 82 | 0.2023 → 0.2047 | 0.0037 → 0.0035 | 0.0080 → 0.0080 | 0.1124 → 0.1120 | 0.0574 → 0.0605 |
| 8,192 | 819 | 819 | 0.2122 → 0.2152 | 0.0389 → 0.0348 | 0.0806 → 0.0779 | 0.2351 → 0.2463 | 0.1728 → 0.1820 |
| 8,192 | 7,373 | 8,192 | 0.2614 → 0.2826 | 0.2571 → 0.2859 | 0.6126 → 0.6987 | 0.9964 → 1.0220 | 0.8585 → 0.9050 |
| 65,536 | 6,554 | 6,554 | 1.6922 → 1.8002 | 0.3037 → 0.2944 | 0.6579 → 0.6797 | 1.3452 → 1.4256 | 1.1760 → 1.2263 |
| 65,536 | 58,982 | 65,536 | 2.2157 → 2.5084 | 2.2032 → 2.5057 | 5.0581 → 5.7758 | 8.6473 → 9.4039 | 8.1274 → 8.7241 |

疎な Query では平均が短くなったケースがあった。65,536 体中 58,982 体（約 90%）のケースでは全 Slot を走査し、直列 Update の平均は 5.0581 → 5.7758 ms（14.2% 増）、p95 は 5.3815 → 6.0792 msだった。同じケースの 4 Worker は平均 8.1274 → 8.7241 ms（7.3% 増）。この負荷では両格納方式の全ケースで直列 Update が最短だった。配置の選択ではページ増設時の参照安定性と、密な走査の負荷の両方を考慮する。

MicroArray の追加 Trace では 7 種類、計 3,240 区間を採取した。各区間の名称、Worker 数、件数を CSV Export で確認した。保存先は `out/q159/trace/ecs-microarray.tracy` と同フォルダの `ecs-zones.csv`。

Debug ビルドと関連テスト 21 件が通過した。MicroArray の増設、確保・構築失敗、再追加、Prefab 復元、Staging の確定、終了時のページ回収と、既存 RotateCube の製品 App での回転を確認した。

## 実際の Transform 更新と描画用 Snapshot の比較

Build Option `CUE_ENABLE_TRANSFORM_MICRO_ARRAY` で `TransformComponent` の格納を切り替える。型、Scene、System、抽出関数は共通。Runner の `--transform` は、全 Entity に Transform を設定し、Seed 188 で選んだ Entity に MeshRenderer を設定する。Camera を 1 体追加し、`World::update()` で対象を移動した後、描画で使う `extract_render_scene()` を呼び出す。Snapshot の破棄は計測区間の外で行う。

```powershell
. scripts/vcpkg_environment.ps1
$env:VCPKG_ROOT = get_vcpkg_root
foreach ($mode in 'OFF', 'ON') {
    $output = "out/transform-$mode"
    cmake --preset windows-vs2026 -B $output -DCUE_BUILD_PERFORMANCE_TOOLS=ON "-DCUE_ENABLE_TRANSFORM_MICRO_ARRAY=$mode"
    cmake --build $output --config Development --target CueWorldQueryTimingProbe
    & "$output/Engine/Tests/Development/CueWorldQueryTimingProbe.exe" --transform > "$output/timing.csv"
}
```

Ryzen 7 3700X、Windows x64 Build 26300、Development。両 Build は同じ MSVC と TracyX 有効設定を使い、計測中は TracyX に接続していない。ウォームアップ 30 回、採取 120 回で、各方式を交互に 3 回ずつ実行した。値は各実行の平均と p95 の中央値で単位は ms。Entity 欄は Camera を除く。CSV は `out/q159/transform-results/` に保存した。

| Entity | 描画対象 | Worker | Transform 更新 Vector → MicroArray（平均 / p95） | Snapshot 抽出 Vector → MicroArray（平均 / p95） |
|---:|---:|---:|---:|---:|
| 8,192 | 819 | 直列 | 0.314 / 0.334 → 0.321 / 0.336 | 0.162 / 0.184 → 0.154 / 0.159 |
| 8,192 | 819 | 4 | 0.305 / 0.344 → 0.322 / 0.341 | 0.162 / 0.218 → 0.158 / 0.184 |
| 8,192 | 7,373 | 直列 | 2.271 / 2.339 → 2.350 / 2.467 | 1.824 / 1.962 → 1.786 / 1.996 |
| 8,192 | 7,373 | 4 | 1.830 / 1.968 → 1.880 / 2.011 | 1.586 / 1.895 → 1.670 / 1.868 |
| 32,768 | 29,491 | 直列 | 9.443 / 10.243 → 10.506 / 14.030 | 8.207 / 8.714 → 8.438 / 9.194 |
| 32,768 | 29,491 | 4 | 7.924 / 8.880 → 8.256 / 9.144 | 8.245 / 9.728 → 8.619 / 10.934 |

全試行で対象の Mesh ID、抽出順、最終 Transform が一致した。疎なケースでは更新の候補が 819 件、密な最大ケースでは Camera 込みで 32,769 件。最大ケースの直列更新は MicroArray で平均 11.3% 増、p95 は 37.0% 増だった。4 Worker では同ケースの更新平均が両方式で短くなり、直列比は Vector で 1.19 倍、MicroArray で 1.27 倍だった。Snapshot はどちらの格納方式でも直列で抽出している。

`TransformComponent` は連続配列を既定とし、MicroArray は A/B 用 Option として残す。これらの値は更新と抽出の CPU 時間を表す。GPU 描画時間や生成・削除を繰り返す Scene への影響はこの計測に含めない。
