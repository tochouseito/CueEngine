# CameraAim — 移動カメラの照準を確認する

[CueEngine #327](https://github.com/tochouseito/CueEngine/issues/327) の検証用プロジェクトです。[Aim.cs](Source/Aim.cs) が既存のカメラ、Spline、物理、ゲーム UI を組み合わせます。カメラ API と同じ版の CueRuntime を含むローカル SDK を使ってください。

## CueEditor での確認

1. フォルダ全体を作業用にコピーし、[CameraAim.cueproj](CameraAim.cueproj) を開きます。起動 Scene は [Aim.cuescene](Content/Scenes/Aim.cuescene) です。
2. Hierarchy で CameraPath と TargetPath を選ぶと、それぞれの往復経路を編集できます。Cover を動かしてから位置を (0, 1, 3) に戻し、保存して開き直します。RailCamera の Script 欄で標的、経路、遮蔽物、背景、切り替え先の参照を確認します。
3. Build Scripts を実行し、Game View を 16:9 にして Play します。中央と、左から幅の 90% の高さ中央に順にマウスを置き、各位置で 6 秒以上観察します。4:3 に変更して繰り返します。Debug Play も同じです。
4. ポインターを映像の余白、または Scene View に移動します。表示が Outside に変わり、白い十字と命中点が消えます。標的の追跡は独立して続きます。

| 経過 | カメラ | 表示の確認 |
|---|---|---|
| 0〜2 秒 | Rail | 左右移動中も白い十字の中心と命中点が一致 |
| 2〜4 秒 | Blend | 視点と画角の補間中も水色の枠が標的の中心を追跡 |
| 4〜6 秒 | Shake | 位置と回転が揺れても枠が追従。6 秒で Rail に戻る |

標的は 2 秒ごとに往復します。中央で標的が手前のオレンジ色の壁に隠れると、命中点は橙色（Cover）、追跡は Occluded です。右端では命中点が緑（Target）と青（Backstop）に変わります。標的の中心が見える間だけ Visible と水色の枠が出ます。中心が画面外に出ると Offscreen になり、枠が消えます。

Update で標的を動かし、物理更新後の LateUpdate で二本のレイを使います。一本は Input.Pointer() から最初の命中位置を取り直して投影します。もう一本は標的の投影位置に向けて飛ばし、最初に当たるのが標的自身かを判定します。標的と経路は親を持たない構成です。

## Windows x64 で再現する

ビルド設定はウィンドウ 1280×720、60 FPS にします。16:9 の中央と右端の試験点は (640, 360)、(1152, 360) です。4:3 は左右に 160 px の余白ができるため、右端の試験点を (1024, 360) に変更します。余白の (80, 360) では命中点が出ないことを確認します。

開発者向けの自動試験はリポジトリ直下で次の順に実行します。未使用の作業用コピーを指定してください。保存試験はそのコピーの Scene を更新します。

```powershell
Copy-Item Samples/CameraAim out/CameraAimCheck -Recurse
pwsh -NoProfile -File scripts/codex_build.ps1 -Target CueEditorApplicationTests
& out/build/windows-vs2026/Engine/Tests/Debug/CueEditorApplicationTests.exe --prepare-sample (Resolve-Path out/CameraAimCheck/Content/Scenes/Aim.cuescene).Path
pwsh -NoProfile -File scripts/codex_build.ps1 -Configuration Debug -GameProject out/CameraAimCheck/CameraAim.cueproj -GamePlatform Windows -GameArchitecture x64 -Target 'Cue.GameAppPackage,CueScriptPlayTests'
ctest --test-dir out/build/windows-vs2026 -C Debug -R '^Cue\.Script\.CameraAim$' -V
pwsh -NoProfile -File Engine/Tests/Script/VerifyCameraAim.ps1 -App out/CameraAimCheck/Build/Windows/x64/Debug/App
cmake --preset windows-vs2026
```

Play 試験は実際に受け取った描画フレームのカメラ行列と標的の World 行列から枠の中心を再計算します。hit と lock は各軸の最大誤差を画面の幅または高さで正規化した値で、許容値は 0.00001 です。Windows App 試験は既定設定の検証用コピーに対して画面比を一時指定し、起動したプロセスのウィンドウだけにマウス入力を送ります。終了後は起動設定を復元します。

## #327 の検証結果

Windows x64 Debug で EditorApplication の編集・保存・再読込を実行し、再読込前後のシリアライズ結果が一致しました。そのコピーを PlayHost の通常起動、デバッガー接続起動、Windows 製品 App のビルドで共用しました。

| 実行方法 | 画面比 | 命中点の最大誤差 | ロック枠の最大誤差 |
|---|---|---|---|
| Play | 16:9 | 0.00000006 | 0.00000006 |
| Play | 4:3 | 0.00000006 | 0.00000006 |
| Debug Play | 16:9 | 0.00000006 | 0.00000012 |
| Debug Play | 4:3 | 0.00000006 | 0.00000012 |

Windows 製品 App の両画面比で、Rail、Blend、Shake の各段階に Cover、Target、Backstop の命中と、Visible、Occluded、Offscreen の切り替えを確認しました。領域外では Outside に切り替わり、投影誤差の警告は 0 件でした。どちらも正常終了しました。

さらに Rail 中の描画画像を各 1 枚読み戻し、十字と命中点の各色の画素範囲から中心を計算しました。16:9 の 1280×720 画像では白と橙がともに (640, 360)、4:3 の 960×720 画像では白と緑がともに (864, 360) でした。4:3 の画像には左右の余白を含みません。カメラの全段階は描画データと実行ログで照合しました。Editor の操作とポインター入力は自動試験で再現しました。
