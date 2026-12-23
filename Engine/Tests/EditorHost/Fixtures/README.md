# アニメーションの統合試験

検証には Windows、DirectX 12 対応の実 GPU と対応する構成の EditorHost、PlayHost、CueRotateCubeIntegrationTests を使用します。リポジトリのルートで実行します。VCPKG_ROOT が未設定なら `-VcpkgRoot` で vcpkg のルートを指定します。

```powershell
pwsh -NoProfile -File scripts/codex_build.ps1
pwsh -NoProfile -File Engine/Tests/EditorHost/AnimationIntegrationTests.ps1 -Mode Actors
pwsh -NoProfile -File Engine/Tests/EditorHost/AnimationIntegrationTests.ps1 -Mode Rig
pwsh -NoProfile -File Engine/Tests/EditorHost/AnimationIntegrationTests.ps1 -Mode RigNoIK
```

実行ごとに out の下に検証用プロジェクトを作り、Editor の通常の手順で開いてスクリプトをビルドします。`-FixtureParent` でコピー先の親を変更できます。確認用にコピーと観測記録 play.txt を残します。元のプロジェクトを開いて保存する必要はありません。動作中の Editor や製品 App との競合を避けるため、同じコピーの複数起動は避けてください。

## Actors

4 関節の小さな確認用 Mesh を 2 体で共有します。上側の個体は Idle、Walk、Run、Idle の順で移動速度を変え、途中で上半身の単発動作を重ねます。下側は片腕だけに加算レイヤーを適用し、別速度で動くクリップを一時停止、再開します。再生状態は Editor が子プロセスから実際に受け取った描画データで検証します。

スクリプトのイベント記録は、クリップ・通知・Tick の順で以下と照合します。描画フレームが飛んでも、更新側の通知が欠けたり重複したりすると失敗します。

```text
event 1 11 45
event 3 33 96
event 1 11 105
event 1 11 165
finished 271
```

## Rig

同じ動作を異なる体格で確認するため、直方体で構成した 9 関節の検証用モデルを使用します。Walker の歩行と攻撃を Shorter にリターゲットします。Shorter はモデル付属の 2 クリップに続く 2 クリップを再生します。変換設定をモデル横の .cueretarget に保持します。

Play のスナップショットで足の重み、段差の高さ補正、斜面の法線、歩行と攻撃の切り替えを確認します。床、斜面、壁は物理判定専用で画面には描画されません。400～450 Tick の 10 Tick ごとのワールド座標も照合し、どちらかが壁を通過した場合は失敗します。

## 製品 App と照合する場合

出力されたコピーの .cueproj を使用して Windows x64 Release をビルドします。Actors は `CUE_ANIMATION_OBSERVATION`、Rig は `CUE_RIG_OBSERVATION` に未使用のログファイルの絶対パスを設定して製品 App を起動します。記録は追記式です。Actors は 271 Tick 以降、Rig は 450 Tick 以降まで進めて play.txt の同じ更新区間と照合します。これらの環境変数は検証用のスクリプトだけが参照します。
