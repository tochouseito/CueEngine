# TimelineFlight — 飛行経路と演出の同期

[#336](https://github.com/tochouseito/CueEngine/issues/336) 用の CueRuntime サンプル。
Scene v28 と Timeline API を含む開発版で [TimelineFlight.cueproj](TimelineFlight.cueproj) を開く。
**Script → Build Scripts** の後、Game View を開いて **Play** を押す。操作は不要。

青い機体が手前の線に沿って進む。最初は 3 m/s、次は 6 m/s。
目印に達すると奥に 3 機の編隊が現れ、カメラが右側へ回り込む。
等速の一巡は 4 秒、倍速では同じ 4 秒間に 2 回通過する。
一時停止中は演出の時計と機体の移動を止める。再開後の 2 秒の境界は実時間で約 0.3 秒遅くなる。
最後にシーク、停止、再生し直しを行い、1 秒待って最初から繰り返す。

## CueEditor で変更する

1. [Flight.cuescene](Content/Scenes/Flight.cuescene) の **表示 → タイムライン** を開く。
   **Score** は秒、**Route** は Path の距離。トラックを選択してイベントのひし形を動かすか、
   一覧で開始と区間長を入力して Enter で確定する。
2. **Route** の起点は Path の Spline マーカー **Gate**。Inspector でマーカーの距離を変えると、
   そこからの差分を保ったまま 3 つのイベントが移動する。編隊の出現場所は別途 Hierarchy の
   **Gate** オブジェクトで、旋回先の位置と向きは **Orbit** カメラで編集する。
3. **Score** の音源は [SpatialAudio](../SpatialAudio/README.md) の風音と衝撃音を複製した試験用ループ。
   どちらも BGM バスを使用する。音源を変更する場合は、登録した音声を選んで BGM とループを指定する。
4. **Ctrl+S** で Scene を保存し、開き直して Play する。製品 App では同じ Scene を起動 Scene に指定して
   Windows / x64 で再ビルドする。編集でイベントを削除して作り直すと ID も変わる。

| 基準 | Track / 対象 | Event ID 末尾 | 開始～終了 | 演出 |
|---|---|---|---|---|
| 秒 | BGM / なし | 102、103 | 0～2、2～4 | Air → Impact |
| 秒 | Drive / Craft | 105、106 | 0～2、2～4 | Ion → Burst |
| 距離 | Squad / Gate | 202 | Gate + 0～5.5 m | Vanguard を 1 枠のプールから出し入れ |
| 距離 | Orbit / Orbit | 204 | Gate + 1.5～6.75 m | 0.5 秒ブレンドして旋回 |
| 距離 | Comms / Craft | 206 | Gate + 3.75 m | 通過通知 |

[FlightDirector.cs](Source/FlightDirector.cs) が 2 本の Timeline を ID で指定する。
速度は Route の全長 ÷ Score の秒数から求める。演出の位置や素材は Scene 側で管理する。
シークでは区間の Restore が通知され、カメラを復元する。通過した敵や音は再発生させない。

## 自動検証

リポジトリ直下の PowerShell 7 で、音声出力を有効にした Windows 環境から実行する。
配布サンプルを直接編集せず新規の作業用コピーを使う。構成生成とビルドの成功を各段階で確認する。

```powershell
$work = "out/TimelineFlight-$([guid]::NewGuid().ToString('N'))"
Copy-Item -LiteralPath Samples/TimelineFlight -Recurse -Destination $work
$project = "$work/TimelineFlight.cueproj"
pwsh -NoProfile -File scripts/codex_build.ps1 -Configuration Debug -GameProject $project -GamePlatform Windows -GameArchitecture x64 -Target CueTimelineFlightTests
$scene = "$work/Content/Scenes/Flight.cuescene"
$driver = 'out/build/windows-vs2026/Engine/Tests/Debug/CueTimelineFlightTests.exe'
$saved = Join-Path (New-Item -ItemType Directory -Path "$work/Intermediate/Author/Scenes" -Force).FullName 'Flight.cuescene'
& $driver --author (Resolve-Path $scene).Path $saved
if ($LASTEXITCODE) { throw 'Editor save failed' }
Copy-Item -LiteralPath $saved -Destination $scene -Force
cmake --build --preset windows-vs2026-debug --target Cue.GameAppPackage
ctest --test-dir out/build/windows-vs2026 -C Debug -R '^Cue[.]Script[.]TimelineFlight$' --output-on-failure
pwsh -NoProfile -File Engine/Tests/Script/VerifyTimelineFlight.ps1 -Project $project
pwsh -NoProfile -File scripts/codex_build.ps1
```

- [検証ドライバー](../../Engine/Tests/Script/TimelineFlightTests.cpp) は CueEditor の EditorApplication で
  空のリストに両方の Timeline を追加して保存し、再読込した全定義を照合する。PlayClient で
  CuePlayHost を起動し、ゲームの描画データから編隊の出入り、カメラ、粒子の色を調べる。
- [照合スクリプト](../../Engine/Tests/Script/VerifyTimelineFlight.ps1) は起動のたびに Scene を読み直す。
  各ログを共通の期待列と照合し、出力先の Events.csv に発火順、Timeline・Track・Event の完全な ID、
  対象、動作、イベントごとの累計通知回数、ミリ秒またはミリメートルでの位置を記録する。
  期待列は初期配置専用。検証用の期待値をゲームの動作決定には使わない。

## 検証結果

Windows x64 Debug、製品 App は 1280×720、目標 60 FPS。保存・再読込した Scene で
Play 2 回と Cook 済み App 2 回を実行し、全 4 回で 45 件の通知と 8 件の制御記録が期待列と一致した。
時刻やスレッド名などログ固有の部分を除いた記録も 4 回とも一致した。

| 確認対象 | 結果 |
|---|---|
| 速度変更 | 3 m/s で 1 周、6 m/s で 2 周。全 3 周で 3 m に編隊、4.5 m に旋回、6.75 m に通知、8.5 m と 9.75 m に各区間を終了 |
| 秒基準 | 両速度で 2 秒に Air → Impact、Ion → Burst の順。4 秒で先頭に戻る |
| 一時停止・再開 | 約 0.3 秒間の停止中に両方の位置が不変。再開で開始通知の重複なし |
| シーク・停止 | 1 秒と 6 m に Restore 各 2 件、追加の編隊出現なし。停止後に両方とも原点から再開 |
| ID 末尾別の通知数 | 102 と 105 が各 9、103 と 106 が各 4、202 と 204 が各 8、206 が 3。Enter 以外も含む |
| Play の描画データ | 編隊の出現・退場が各 3 回、補間途中と旋回後の視点、粒子 2 色、音声出力あり |

初回の製品 App は旋回中の Effect 描画で逆行列の残差エラーを検出した。
投影と View 基底の反転を分離して修正し、上記の照合と WARP の
`Cue.Renderer.DX12.EffectParticles` で再検証した。GUI の目視と音の聴き分けは自動試験に含まない。
