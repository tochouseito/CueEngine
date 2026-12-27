# Dungeon の移行試験

対象は Windows x64 のローカルにある、信頼できる Dungeon のプロジェクトと移行済みコピー。PowerShell 7.4 以降、Visual Studio 2026、CMake 4.2 以降を使用する。ゲーム用 Script DLL をロードし、製品 App を別プロセスで実行する。

1. 検証用ツールにリンクする CueEngine の `Cue.Scene` と `Cue.ScriptRuntime.Windows` をあらかじめ同じ構成でビルドする。以下の例では Development を使う。
2. 元プロジェクトには公開時の `Build/Windows/x64/Release/App/Dungeon.exe` を残しておく。移行版には `Development/Runtime/CueGame_Dungeon.dll` と `Release/App/Dungeon.exe` を用意する。M27 の移行先ではセーブに共通のスロット API を使う。
3. 参照 DLL の再ビルドには旧方式で Dungeon をビルドできる SDK を用意する。現行の Loader がサポートする旧 ABI も使える。参照 DLL と移行 DLL が実際に返す ABI はそれぞれの SDK の `Engine/Source/Script/Public/Script/Abi.h` と一致する必要がある。
4. リポジトリのルートから次を実行する。パスは各自の検証先に合わせる。

```powershell
pwsh -NoProfile -File Tools/CueRuntimeMigration/Tests/VerifyDungeon.ps1 `
    -EngineBuild out/M26Bench/Build -HostConfig Development `
    -LegacyEngineRoot "$env:LOCALAPPDATA/CueEngine/Engines/engine-0.1.0-preview.52-windows-x64" `
    -OriginalProject ../Dungeon/Dungeon.cueproj `
    -MigratedProject out/d281/Game/Dungeon.cueproj
```

`-MigratedProject` を省略すると旧版単独の基準確認を行う。`-SkipApp` を付けると製品 App を起動しない。この場合は画面と実機起動を未確認とする。
`-HostConfig` は検証ツールがリンクする Engine 用の構成で、ゲーム DLL は常に Development。元の製品 App は Release、移行版は `-AppConfig` で選択できる。
各回のログ、両 DLL のメタデータと Script の割り当て順、セーブ、App の検証レポートと移行版の画像は、新規の `out/CueDungeonCheck-xxxxxxxx` に保存する。別ドライブを使う場合は既存の親ディレクトリを `-WorkRoot` に指定する。

## 比較の範囲

- 既存の元版 DLL は過去のソースで作られている可能性がある。参照用に元の Source と起動 Scene を新規領域へ複製し、`.cueproj` の `engineVersion` だけを指定した旧 SDK に合わせ、Development DLL をビルドする。既存のゲーム、Engine、Editor のビルド先には書き込まない。
- Play と同じ Game Module Loader で DLL を開き、各型の生成・破棄を試す。実ファイル、登録順、ABI、型 ID、Schema、プロパティ ID、型・既定値・列挙選択肢・Asset 種別、編集可能かを照合する。Scene／Prefab は相対パスと SHA-256 の一致を求め、両版で実際の `parse → serialize → parse` を行う。Object ID、Script インスタンス ID、値、有効状態、順序、Prefab 参照を検査し、全 Script を DLL の登録に照合する。
- 旧方式の `DungeonStorage.cpp` でバージョン 2 のセーブと音量設定を作り、旧セーブ形式と装備の矛盾を確認する。M26 以前の移行例が比較先の場合は両側のネイティブ実装を照合する。M27 の C# の読み書きは次の全章試験で確認する。
- 元の配布物および移行版の複製をそれぞれ 48 フレーム動かす。静的登録、カメラ、シミュレーション、タイトルのメッシュ数、正常終了、進行の非破壊を確認する。移行版では、音量設定が同じでセーブがある場合とない場合の FinalColor をそれぞれ PPM に書き出し、続行と進行状況の欄に画素差があるか確認する。元の配布物では画像取得引数を使用できない。

## M27 の全章試験

M26 で移行済みのプロジェクトを比較元に使う。旧ゲームの DLL と新ゲームの DLL はともに Development、
新しい Debug Play のみ Debug DLL を用意する。実行時のアセットは両者で同一にする。
次の例では Debug ビルドした PlayHost とそのライブラリを使用する。

```powershell
$work = 'D:/CueEngineArchive/M27Dungeon'
$tests = 'Tools/CueRuntimeMigration/Tests'
$build = (Resolve-Path out/build/windows-vs2026).Path
cmake -S "$tests/DungeonValidation" -B "$work/Probes" -G 'Visual Studio 18 2026' -A x64 `
    "-DengineBuild=$build" -DhostConfig=Debug "-DoriginalSource=$((Resolve-Path ../Dungeon/Assets/Source).Path)"
cmake --build "$work/Probes" --config Debug --target PlayCampaign
pwsh -NoProfile -File "$tests/VerifyCampaign.ps1" -Before out/r281/After -After "$work/After" `
    -Probe "$work/Probes/Debug/PlayCampaign.exe" -Editor "$build/bin/Debug" -Output "$work/Compare"
python -B "$tests/DungeonValidation/PlayApp.py" "$work/After/Build/Windows/x64/Debug/App" `
    "$work/Product" "$work/Compare/Before" ([Environment]::GetFolderPath('LocalApplicationData'))
python -B "$tests/DungeonValidation/PlayApp.py" "$work/After/Build/Windows/x64/Debug/App" `
    "$work/ProductResume" "$work/Compare/Before" ([Environment]::GetFolderPath('LocalApplicationData')) --resume
```

- 比較先と出力先のパスは手元の配置に合わせる。Compare、Product、ProductResume は毎回新しいフォルダーにする。
- 旧方式は子の `LOCALAPPDATA` を分離する。共通スロット API は Windows の既知のフォルダーを使うため、
  PlayHost へ渡す Project ID を毎回新規に発行する。製品 App は複製し、複製先の
  `GameStartup.cueapp` と `GamePackage.cuepackage` の Project ID を合わせて変更する。
  試験では旧形式の campaign.txt 相当を 0.cuesave、audio.txt 相当を 1.cuesave として読む。
- Play は PlayClient 経由のキーボード・ポインター入力で操作する。Debug Play は自分で起動した子だけに
  デバッガーを接続してから実行する。製品 App の試験は Windows 上で子ウィンドウへ入力を送り、
  進行ログの順序と全章のセーブを旧方式と照合する。負荷によって時間指定の移動に誤差が生じる。
- `wallMsPerTick` はタイトル表示からタイトル復帰までの経過時間を確定 Tick 数で割った値。
  フレーム制御、IPC、ポーリングも含む。ピークワーキングセットは終了要求前の PlayHost 子プロセスの値。
  Script 単体の CPU 時間や GPU の描画時間は測定していない。

### M27 での比較結果

同一の Windows x64 Debug PlayHost で、M26 移行版（ゲーム固有の C++ を含む）と
M27 移行版（C# と共通 API）を各 1 回実行した。記録先は検証機の `M27Dungeon/Compare03`。
同時に別のテストも実行していたため、実行環境の揺らぎを含む。速度やメモリの傾向を判断できる反復数ではない。

| 経路 | 更新回数 | 経過時間（ms） | 1 更新あたりの経過時間（ms） | ピークワーキングセット（バイト） |
|---|---:|---:|---:|---:|
| M26 Play、Development DLL | 2,134 | 35,973.4 | 16.8573 | 194,863,104 |
| M27 Play、Development DLL | 2,135 | 35,822.9 | 16.7789 | 200,237,056 |
| M27 Debug Play、Debug DLL | 2,114 | 35,641.6 | 16.8598 | 198,213,632 |

3 経路とも、タイトル開始からエンディング後のタイトル復帰までゲームが報告した 25 件のイベントの順序が一致した。
報告したスクリプトの ID は比較から除いた。公開関数内の Report は実行中の DungeonRun を発信元として記録する。
各章のセーブもバイト単位で一致した。第 1 章のバージョン 2 からの再開、バージョン 1 の第 3 章からの再開を確認した。
未所持の剣を装備済みとした旧形式は拒否し、続行ボタンを表示しない。音量の読込後、音楽の音量を
42% から 32% に変更すると、ほかの 2 項目を保持したまま音量スロットに保存された。

Windows x64 Debug 製品 App の通常起動でも、全章を通した 25 件のイベントと 3 件のセーブが一致した。
エンディング後のタイトルで続行操作をしても再び章が始まらず、終了時にセーブが変化しないことを確認した。
検証中の更新は静的登録のゲームコードを使用した。記録先は `M27Dungeon/Product03`。
別の起動で M26 Play の第 1 章クリア時のセーブを読み込ませると、続行操作で第 2 章から再開し、
起動と終了でセーブのバイト列が変わらなかった。記録先は `M27Dungeon/ProductResume`。

別に、元の Preview 52 の DLL（ABI 17）と移行先（ABI 29）を比較し、8 型、42 項目、29 割当、
113 保存値が一致した。旧 Release 製品 App と新 Debug 製品 App の起動時メッシュはともに 11。
移行先の 48 フレーム目でセーブの有無を変えると、続行欄で 2,975 画素、進行状況欄で 19,637 画素の差が出た。
この検証は `CueDungeonCheck-136f7d87` に記録した。初回起動結果には 2 通りの構成が含まれるため、
製品 App 同士の実行時間は比較しない。

### 配布 SDK での再現と制約

[移行と復元](../../Examples/Dungeon/README.md) の手順で、対象 SDK のルートから
`Migrate.ps1 -ScriptOnly` を使い、出力プロジェクトを同じ SDK の Editor で開く。
ゲームのアセットと M26 との比較用 DLL は別途用意する。共有ソースは移行時に組み込まれるため、
移行後の編集は出力先の `Assets/Source/*.cs` で行う。M26 のセーブは既存スロットと自動同期されない。
公式配布版の特定の SDK での動作確認には、対応する変換器・SDK・PlayHost を揃えたビルドが必要になる。
今回の比較はローカルのソースから生成したもので、Editor の画面操作や Visual Studio のブレークポイント、
個々のコールバックの実行順、音声波形、GPU の描画時間はこの全章試験では照合していない。

## 初回の確認結果（ABI 24）

検証記録は `out/CueDungeonCheck-561f8c4c` に保存した。既存プロジェクトは Preview 45 指定で、既存の Development DLL は 6 型の古い構成だった。
現行ソースから Preview 60 の SDK で参照用 DLL を作り直したところ、移行前後とも ABI 24、8 型、42 プロパティで一致した。
Scene 6 件、Prefab 1 件で 29 インスタンスと 113 件の保存値を照合した。セーブと音量の往復、旧形式、装備不整合の拒否も通過した。

| Windows Release App | 描画数 | 更新数 | メッシュ数 | カメラ・静的登録・正常終了 |
| --- | ---: | ---: | ---: | --- |
| 元の配布物、セーブあり | 48 | 55 | 11 | 確認 |
| 移行版、セーブあり | 48 | 52 | 11 | 確認 |
| 移行版、セーブなし | 48 | 50 | 11 | 確認 |

移行版の 1280×720 の描画結果でセーブの有無を比較すると、続行欄は 3,444 画素、進行状況欄は 20,352 画素に差があった。
差分は各位置の RGB いずれかが 16 階調を超えて異なる画素の数である。表示文字列そのものは自動判読していない。

## 全章の移行・復旧試験（ABI 25）

現行ソース SDK（バージョン表記 Preview 60）で、同じコンテンツの `native-cpp` と `cue-runtime` を別々にビルドした。
通常モードで子プロセスの `LOCALAPPDATA` を試験ごとに分けた。元のプロジェクトと通常プレイのセーブは実行先に使っていない。
ログは `out/dc281`、登録・保存・タイトル描画の再試験は `out/CueDungeonCheck-3c42fb0d` にある。いずれもローカルの検証出力。

| 経路 | 操作と確認方法 |
| --- | --- |
| Play | Editor と同じ `PlayClient` と `CuePlayHost` で Development DLL を起動。入力を送り、画面に渡す UI、描画用の座標、イベント、保存ファイルを照合 |
| Windows 製品 App | Windows x64 Release、1280×720、60 FPS 設定。起動した `Dungeon.exe` のウィンドウにキー・マウス入力を送り、進行ログ、保存ファイル、終了コードを照合 |
| 旧 SDK への復旧 | `Migrate.ps1` で退避した旧版を `Restore.ps1` で新規フォルダーへ復元。対象 271 ファイルのパスと SHA-256 が一致。Preview 52 の PlayHost と Release App でも全章を確認 |

### 手順と判定

1. タイトルから新規開始し、剣士で短剣と回復薬を購入、短剣を装備する。青銅の保管庫で番人を倒し、歯車を回収して帰還する。
2. 下層保管庫で番人 2 体を倒し、歯車を回収して帰還する。別試験で第 1 章のセーブを移行前後で交換し、敗北後の再挑戦で所持金・装備・初期位置が復元され、再攻略後のセーブが通常攻略時と一致することも確認した。
3. 封印砦で鍵のない状態では扉を通れないことを確認する。鍵を取り、扉を開けて番人を倒し、歯車を持って帰還する。Play では罠、ポーズ中の移動停止、防御、扉の描画数の変化も確認した。
4. クリア後にエンディングを表示し、タイトルに戻る。踏破済みの状態で再起動し、続行できないことを確かめる。別試験で旧形式のセーブからの再開、斥候の選択、音楽設定の 70% から 60% への変更と再起動後の保持も確認した。

| クリア時 | 所持金 | 経験値 | 次の章 |
| --- | ---: | ---: | --- |
| 青銅の保管庫 | 6 | 20 | 下層保管庫 |
| 下層保管庫 | 14 | 40 | 封印砦 |
| 封印砦 | 29 | 70 | なし |

全章の `campaign.txt` がバイト単位で一致した。Preview 52 と移行版の製品 App の間でも互いに第 1 章のセーブを引き継ぎ、残り 2 章をクリアした。

### 実行順の比較

比較専用のビルドでは `Cue.Script` 内の実際の呼び出し直前に型、インスタンス、Entity のインデックス、更新 Tick を記録した。
各 Tick 内の並びを残し、同じ順の更新が連続した部分だけを 1 回にまとめて比較した。待ち時間による Tick 数の差は許容する。
移行前後で `start`、`on_enable`、`update`、`on_disable`、`stop` の順序が一致した。
再開を含む Play では UI、進行ログ、保存結果の 90 行が一致した。各章で再起動する製品 App ではゲームイベント 28 件が旧 SDK も含めて一致した。
呼び出し記録用の変更は試験フォルダーに限定した。記録を外して通常の Release 製品 App も再ビルドした。

再起動を挟まない通しプレイでは、移行前後の Play と通常の Release 製品 App の 4 通りで、タイトル開始からエンディング後のタイトル復帰までの進行イベント 25 件が同じ順に発生した。
Play では両版とも延べ 24 インスタンスが開始し、全件が有効化・無効化・終了を各 1 回通過した。更新 Tick 数は移行前 2,045、移行後 2,054 だった。
照合結果は `out/dc281/comparison.log` にある。初回の自動操作で入口の脇にぶつかったため、以降は帰路でプレイヤーの描画座標を確認し、左右の移動入力で入口中央に合わせた。ゲーム内の位置や進行状態を直接書き換える操作は行っていない。

### 復旧時の注意

旧プロジェクトの当初の指定は Preview 45 だった。この SDK で復元直後の C++ をビルドすると `ScriptCollision` などが未定義になり、Scene 形式も対応範囲を超える。
Dungeon のネイティブ版は全章を動作確認した Preview 52 を指定する。退避前に旧 SDK でゲームをビルドできることを確認し、ゲームのセーブと音量設定も別途退避する。

移行前後とも、追加 Scene の Inspector 操作と音源の個別停止について警告が出る。今回の 4 Scene は同じ BGM を指定している。曲の切り替えや音声出力の波形、Editor 画面の手操作、Debug Play はこの試験の対象外。

## 旧方式撤去後の再検証

Dungeon の指定 SDK は Preview 52（Script ABI 17）。元プロジェクトを残し、移行ツールで CueRuntime 版とバックアップを作成した。
バックアップから別のフォルダーへ復旧し、元、バックアップ、復旧先で対象 199 ファイルの SHA-256 が一致した。
旧版はインストール済みの Preview 52、移行版は Preview 60 を基にした現行の作業ツリー（ABI 25）で再ビルドした。
旧方式での作成やビルドを現行 SDK で再許可する必要はない。

| 検証 | 結果 |
|---|---|
| 参照 DLL と移行 DLL | 6 Scene、1 Prefab、8 型、42 項目、29 割り当て、113 保存値が一致。意図的に現行 SDK と旧 DLL を組み合わせた照合は拒否 |
| セーブとタイトル | 旧形式、装備の不整合、音量、進行データを検査。各 48 フレームを描画し、移行版の続行欄で 3,444 画素、進行状況欄で 20,352 画素の差を確認 |
| 通し攻略 | 通常の Windows Release App と Play で、両版ともタイトル、新規開始、全 3 章、エンディング、タイトル復帰の 25 イベントが一致 |
| 再起動と復旧 | App の章ごとの再起動で 28 イベントが一致。双方の第 1 章セーブを相手側で読み、第 2・3 章を攻略。各章のセーブは Play を含めてバイト一致 |
| Play の順序 | 同一の現行 Development PlayHost で旧 DLL と移行 DLL を比較。通し 24 インスタンス、章再開等 28、相互セーブ・敗北後の再挑戦 10 で、連続する同一順の更新をまとめた呼び出し順が一致 |
| 旧 SDK での再起動 | Preview 52 付属の PlayHost と復旧版 Release DLL でも章再開、全章攻略、旧セーブ読み込みを確認 |

呼び出し記録は検証用コピーに限定した。通し攻略の更新 Tick は旧版 2,043、移行版 2,045。
ビルドと製品 App の並行実行時、移行版の Play で第 3 章の Tick 待ちが 1 回タイムアウトした。
待ち時間と操作を変更せず単独で再実行して成功した。原因は未特定。追加 Scene の Inspector と音声の警告は引き続き発生する。
ローカルの検証記録は `out/r281/` の `hashes.log`、`verification.log`、`negative.log`、`results.log` に保存した。

### 第 3 章の Tick 待ちの再検証

移行版の Development PlayHost で、章ごとの再開を含む全章攻略と旧セーブの読み込みを 3 回実行した。
前回と同じ操作プログラムと 9 秒の Tick 待ちを使い、各回で Play と製品 App のセーブ先を分けた。
並行して移行版の Windows Release App でタイトルを 3,600 フレーム描画し、復旧版を Preview 52 で毎回新しいビルド先に Release ビルドした。

3 回とも第 3 章の鍵取得後に入口へ戻り、エンディングまで到達した。製品 App とビルドもすべて終了コード 0 だった。
単独実行時と比べて、進行ログ・UI・チェックポイントの 90 行と全 3 章のセーブが一致した。
更新 Tick は順に 2,103、2,071、2,170。連続する同一順の更新をまとめると、28 インスタンスの呼び出し順も一致した。
前回のタイムアウトは今回の負荷では再現せず、原因は未特定。ローカルの照合記録は `out/final281/verification.log` に保存した。
