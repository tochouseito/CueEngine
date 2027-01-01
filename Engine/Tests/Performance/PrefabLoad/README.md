# Prefab の連続生成とプール再利用を計測する

[#331](https://github.com/tochouseito/CueEngine/issues/331) の比較プロジェクト。
CueRuntime の [Driver](Source/Driver.cs) から同じ Room を 3 回開く。
[Wave](Source/Wave.cs) は [NativeBase](Source/Native/Load.h) で複数の非同期要求を追跡する。
普通にゲームを作る場合の C# コードは [PrefabPool](../../../../Samples/PrefabPool/README.md) を参照。

## 準備

- Windows x64、Development、TracyX 有効の CueEngine ビルドを使う。
  `CUE_ENABLE_TRACYX=ON` と `CUE_TRACYX_SOURCE_DIR` を確認する。
- 同じ TracyX の `tracy-capture.exe` と `tracy-csvexport.exe`、Python 3.10 以降を用意する。
  コマンド中の Tool のパスはローカルの配置に合わせて変更する。
- リポジトリルートで実行する。試験用のコピーと結果の出力先にはそれぞれ未使用のディレクトリを選ぶ。
  既存のゲームの設定やファイルを変更する必要はない。

```powershell
$project = 'out/b331'
if (Test-Path $project) { throw 'Choose a new project directory.' }
Copy-Item -Recurse -LiteralPath Engine/Tests/Performance/PrefabLoad -Destination $project
pwsh -NoProfile -File scripts/codex_build.ps1 -Configuration Development -GameProject "$project/PrefabLoad.cueproj" -Target 'CuePrefabLoadPlay,Cue.GameAppPackage'
if ($LASTEXITCODE) { throw 'Build failed.' }

python -B Engine/Tests/Performance/MeasurePrefabPool.py --project $project --output out/pool-run-01 `
    --capture out/m16-script-cpu/tools/capture/Release/tracy-capture.exe `
    --export out/m16-script-cpu/tools/csv/Release/tracy-csvexport.exe
if ($LASTEXITCODE) { throw 'Check game.log and capture.log in the last case directory.' }

# 終了後に通常の開発構成へ戻す
pwsh -NoProfile -File scripts/codex_build.ps1
```

`--host Play` または `--host App`、`--load Small` または `--load High`、
`--mode Spawn` または `--mode Pool` で条件を絞れる。
`--analyze` は同じ出力先で CSV を読み直して再集計する。起動・再キャプチャは行わない。
Play は CueEditor と同じ Embedded PlayClient と実際の CuePlayHost、App は Cook 済みのゲーム実行ファイルを使う。
このプロジェクトは計測用の環境変数を使うので、上記スクリプトから起動する。

## 比較条件

| 設定 | Small | High |
| --- | ---: | ---: |
| 要求間隔（更新） | 6 | 1 |
| 1 回の出現数 | 20 | 120 |
| 出現から回収要求まで（更新） | 18 | 18 |
| プールの初期数・上限 | 4 | 19 |

- シードは毎回 331。発行順の乱数で座標を決め、非同期処理が完了した順序には依存しない。
  検査対象は同じ Pod の配置と回収。通常生成は `SpawnPrefab` から Ready を待ち、ルートを取得して配置し、`UnloadScene` で破棄する。
  プールは `PreparePool`、`TryAcquire`、`ReturnToPool` を使う。どちらも `SetTransform` 相当の処理を行う。
- 通常生成は初回に 1 体を読み込んで破棄し、プールは同時使用数と同じ更新で返却する 1 枠を事前に確保する。
  増設数は 0。容量不足で予定した個体が出現しなければ失敗とする。
- `Prepare` は初回要求から本計測の最初の発行直前まで。Ready から 6 更新の間に初回の回収を完了する。
  `Steady` は発行開始から 24 更新を除外した残り 96 更新。発行数と実際の出現数を分ける。
  `Wave` は最初の発行から非同期の遅れを含む全個体の寿命終了・回収まで。最後の返却の 6 更新後に記録を書き始める直前までを含む。
- 各回で全件の発行間隔、乱数列、寿命、使用数、待機数、回収と Scene 解放後の状態を検証する。
  通常生成は破棄要求の次の境界まで実体が残る。プールは返却時に使用数から外れ、次の境界で待機に戻る。
  Scene を閉じて 10 更新後の管理メモリを比較し、3 回目が 1 回目を超えた場合は失敗とする。

## 出力の読み方

- `run.tracy` を TracyX Viewer で開く。`GameSession.Update` は Scene の公開・回収、Script、物理などを含む更新スレッドの経過時間。
  別スレッドの処理時間、描画、Present、更新後の統計送信は含まない。TracyX 未接続時は統計を集計しない。
- `CuePool1` メッセージは更新番号、プール総数、通常の Prefab 数、使用中、待機中、返却待ち、
  生存するプールの増設・枯渇累計、World・Asset・Script 用途の CPU 管理メモリと累積確保・解放回数を記録する。
  個々のプールが破棄されると集計から外れる。時刻で直前の更新と対応付けた値が `ticks.csv`。
- `events.csv` の各行は順に準備開始、Ready、Scene 終了要求、各個体の発行、出現、寿命終了、位置の乱数、
  終了要求直前の Private Bytes、プロセスの通算 Peak Working Set。ファイル出力は計測区間外にまとめる。
- `summary.csv` は各回・各区間の結果。`issued` と `appeared` は本計測で発行・出現した個体のうち区間に入る件数で、
  準備用の個体を含まない。時間・確保・解放・管理ピークも区間別に集計する。
  `wave_count`、準備と出現の待ち時間、`peak_active` 以降の列は、同じ回の 3 行で共通の値を示す。
  `peak_active` は Wave 全体の最大使用数、`available` は回収後に戻った待機数。
- `comparison.csv` の時間は 3 回分の定常サンプルをまとめた中央値・p95（上位側の順序統計量）・最大値。
  `allocations` は 3 用途の成功確保回数の区間差分の合計、`peak_bytes` は更新終了時の合計使用量の最大。
  標準コンテナ、外部ライブラリ、GPU メモリなどはこの予算の対象外。更新途中だけの一時ピークは含まない。
  `peak_ws` はプロセス全体の実メモリの通算ピークで、回収判定には使わない。
  `wave_us_per_pod` は全件の回収までの合計更新時間を実出現数で割った値。通常のゲーム更新を含む。
- [計測記録](../../../../Docs/Research/M30-ObjectPool/README.md)
