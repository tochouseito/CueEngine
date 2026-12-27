# M26-07　CueRuntime のゲームスクリプトと移行試験

## 使い方と適用範囲

1. CueRuntime を含む SDK を Hub で選んで作成する。新規プロジェクトの方式は `cue-runtime` で、初期ファイルは `Assets/Source/EmptyBehaviour.cs` になる。旧 SDK にはその SDK の作成方法を使う。
2. Editor の New Script で C# と登録表を更新する。生成したクラスの Start と Update を編集して Build Scripts を実行し、Inspector で割り当てる。独立した同名の .h は C# の削除対象に含まれない。
3. [変換器](../../Engine/Source/CueRuntime/Compiler/README.md) は PowerShell 7.4 以上の Roslyn で検査する。対応範囲外の文は診断してビルドを停止する。生成 C++ はビルド先にだけ置く。Play の DLL と製品 App の Static LIB は同じファイルを使う。
4. [移行ガイド](../../Tools/CueRuntimeMigration/README.md) を使い、旧プロジェクトは元の SDK と一緒に保持し、別のフォルダへ移す。開発版と配布版の両方で旧 C++ の新規作成、Editor での読み込み、ビルドを拒否する。プロジェクトを開くだけで自動変換はしない。

参照型は現在 `Cue.State` に限定する。これを使うインスタンスだけに ManagedStateHeap を持たせる。
最外周のコールバックを抜けるときにフィールドから到達できる値を残し、切断された循環を回収する。
世代と所有元の一致しない参照は無効となる。オブジェクト・アセット参照は既存の ID と寿命規則を使う。
任意の C# クラス、ライブラリや .NET ランタイム全体を扱う機能はない。NativeBase を使うゲームは補助 C++ もレビューする。

## 実行結果

- [CueHub](../../Tools/CueHub/README.md) の Release 版 WPF 画面をテスト専用の履歴で起動し、ローカルの Development 版 SDK を選択した。方式を選ばず 2 件作成し、どちらも `scriptMode=cue-runtime` と初期の `EmptyBehaviour.cs` を確認した。一覧から「Editor で開く」で起動し、Main シーンの Camera と CMake 構成の成功を確認した。
- 未ビルド時はツールバーに `Build required` が表示される。1 件目で `Script → Build Scripts` に成功し、Hub から開き直すと案内が消え、Inspector の `Add Component → Script` に `Empty Behaviour` が表示された。2 件目では未ビルドのまま開き、初回の型照会でエラーが表示されないことを確認した。
- MSVC Debug の単体・変換試験で循環、参照共有、再入、例外後の回収、無効参照、NativeBase の型検査を確認した。
- [CDB の試験](../../Tools/CueRuntimeMigration/Tests/Debug/README.md) で Callback.cs の18行と21行に停止し、続行と例外の発生行を確認した。
- [Visual Studio 実機試験](../../Tools/CueRuntimeMigration/Tests/Debug/README.md#visual-studio-と-cueeditor-の実機試験) は Windows x64、Visual Studio Community 2026（18.13.12511.8）、Editor とゲームの両方を Debug で実施した。Debug Play が Play 子プロセスへ自動接続し、C# の Start と Update で停止した。F10 で 15→16 行、21→22→23 行と進み、スロー時の中断で 25 行目、Editor の診断で `RotateCube.cs(25)` を確認した。デバッガーはネイティブ用で、例外型は `cue::Error`、メンバー名は生成後の表記になる。
- 例外を除いて同じ Editor から再度 Debug Play し、修正後の 24 行目に停止した。さらに接続中の検証用 Play 子プロセスを強制終了し、通常 Play、停止、Debug Play の順に再開した。Game View と Inspector で回転の再開、停止後の編集値の復帰、前回の失敗表示の解除を確認した。
- `Cue.RotateCube.CueRuntime` で Editor の Transform 編集、保存・再読込、Play、Debug Play、停止後の分離、Windows Release App のビルド・実行・Cube の回転を確認した。Cook 済みの Scene と Shader の欠落も検出した。
- [Dungeon の移行例](../../Tools/CueRuntimeMigration/Examples/Dungeon/README.md) はゲーム進行や入力、敵と拾得の判定を C# に移している。UI、セーブ、戦闘状態などの補助処理は Native の C++ に残る。[実行検証](../../Tools/CueRuntimeMigration/Tests/DungeonValidation/README.md) では 6 Scene、1 Prefab、8 型、42 項目、29 割り当てと保存値 113 件を照合した。移行前後の Play と Windows Release App で全 3 章を攻略し、実際の呼び出し順、セーブ互換性、旧 SDK への復旧を確認した。

## 旧方式の隔離と回帰試験

[通常の RotateCube](../../Samples/RotateCube/Source/RotateCube.cs) は既存のプロジェクト ID、シーン、スクリプトの型 ID と設定を保持する。
新規作成する [Empty3D](../../Templates/Empty3D/Source/EmptyBehaviour.cs) と [RotateCube](../../Templates/RotateCube/Source/RotateCube.cs) も初期ファイルは C# のみ。
旧方式を識別する処理は、Hub での登録と移行元の判別に残す。旧 C++ での作成を許す開発版専用の設定は設けない。

- Windows x64 の `Cue.RotateCube.Sample` と `Cue.RotateCube.CueRuntime` で、同梱版と新規作成版の Transform 編集・再読込、Play、Debug Play、終了後の編集値の保持、Release App での回転を確認した。Debug Play は Windows のデバッガーを使う自動試験。
- `Cue.EditorHost.ProjectLegacyUnspecified` と `Cue.EditorHost.ProjectLegacyNative` で起動拒否を確認し、`Cue.Editor.ProjectSwitch` で開いているプロジェクトを維持することを確認した。`Cue.Project.GameBuildService` は IDE、Script、App の各要求を検証する。
- `Cue.Script.GameConfigurations` で Debug、Development、Release の各ゲーム DLL の型情報、設定変更、停止・再開、例外伝達を確認した。
- [移行試験](../../Tools/CueRuntimeMigration/Tests/Verify.ps1) は [テスト専用の旧版](../../Tools/CueRuntimeMigration/Tests/Fixtures/Legacy) から変換・復旧する。[SDK 試験](../../Tools/CueRuntimeMigration/Tests/VerifySdk.ps1) は開発版と配布レイアウトの両方で、旧方式を拒否し移行版の DLL と静的ライブラリを生成する。

## RotateCube の比較

Windows x64、Ryzen 7 3700X、Development、TracyX 有効、同じ Probe と Scene を使用。
[計測スクリプト](../../Tools/CueRuntimeMigration/Tests/MeasureRotateCube.ps1) は移行試験専用の旧サンプルを退避し、新しいディレクトリに旧版と移行版を用意する。
各本数で固定 16,666,667 ns、120 回の準備後に 600 回を 3 試行し、1,800 回の `ScriptSystem.Update` を集計した。
実行時生成 Scene のハッシュが一致することを照合した。メモリは計測中のプロセス全体のピークワーキングセットの3試行の中央値であり、TracyX と World を含む。
ビルド時間は構成生成後から Development DLL と静的ライブラリが揃うまで。SDK 側のビルドと C# 変換を含む。描画や GPU 時間は対象外。

| 順番 | 方式 | 初回ビルド 秒 | 本数 | 中央値 µs | p95 µs | ピーク B |
|---|---|---:|---:|---:|---:|---:|
| A 先 | C++ | 16.37 | 1 | 3.68 | 5.59 | 43,593,728 |
| A 後 | CueRuntime | 19.32 | 1 | 3.28 | 5.14 | 43,700,224 |
| A 先 | C++ | — | 100 | 275.05 | 295.43 | 48,943,104 |
| A 後 | CueRuntime | — | 100 | 283.66 | 299.95 | 48,955,392 |
| A 先 | C++ | — | 1,000 | 2,676.05 | 3,962.91 | 56,897,536 |
| A 後 | CueRuntime | — | 1,000 | 1,880.76 | 2,950.46 | 56,893,440 |
| B 先 | CueRuntime | 18.69 | 1 | 3.97 | 5.98 | 43,597,824 |
| B 後 | C++ | 15.60 | 1 | 3.76 | 4.88 | 43,651,072 |
| B 先 | CueRuntime | — | 100 | 268.96 | 309.70 | 48,922,624 |
| B 後 | C++ | — | 100 | 215.13 | 292.63 | 48,918,528 |
| B 先 | CueRuntime | — | 1,000 | 1,944.34 | 4,105.39 | 56,934,400 |
| B 後 | C++ | — | 1,000 | 1,782.00 | 2,747.01 | 56,803,328 |

C# の初回ビルドは約3秒長かった。1,000本では実行順を反転すると中央値の優劣が逆転した。今回の測定から一方が一貫して速いとは判断できない。
RotateCube は Cue.State を使わないので、この結果は GC を多用するゲームには適用できない。
循環参照を含む Cue.State の処理時間、同期待ち、Page 使用量は [GC 負荷試験](M26-07-GC.md) で別に測定した。

```powershell
$tools = @{
    LegacyEngineRoot = "$env:LOCALAPPDATA/CueEngine/Engines/engine-0.1.0-preview.52-windows-x64"
    Probe   = 'out/M26Bench/Build/Engine/Tests/Development/CueNativeScriptTimingProbe.exe'
    Capture = 'out/m16-script-cpu/tools/capture/Release/tracy-capture.exe'
    Export  = 'out/m16-script-cpu/tools/csv/Release/tracy-csvexport.exe'
}
& ./Tools/CueRuntimeMigration/Tests/MeasureRotateCube.ps1 @tools -Output out/trialA
& ./Tools/CueRuntimeMigration/Tests/MeasureRotateCube.ps1 @tools -Output out/trialB -RuntimeFirst
```

## 旧方式撤去後の回帰試験

[Dungeon の実行記録](../../Tools/CueRuntimeMigration/Tests/DungeonValidation/README.md#旧方式撤去後の再検証) に移行・復旧と全章の比較結果を記載した。
RotateCube は旧 C++ を Preview 52（ABI 17）、CueRuntime を現行作業ツリー（ABI 25）でビルドした。
旧プロジェクトを指定していた計測専用の CMake キャッシュは `-DCUE_GAME_PROJECT=` で指定を解除し、
`CUE_ENABLE_TRACYX=ON`、`CUE_BUILD_PERFORMANCE_TOOLS=ON` で現行の `CueNativeScriptTimingProbe` を再ビルドした。
各試行で DLL が返した ABI をビルド元の SDK と照合する。

Windows x64、Ryzen 7 3700X、Development。上記と同じ固定時間、準備 120 回、計測 600 回 × 3 試行。
2 順序 × 2 方式 × 3 本数 × 3 試行の全 36 キャプチャで、同じ Probe、TracyX ツール、本数別の生成 Scene の SHA-256 と最終回転の検査に合格した。
表は `ScriptSystem.Update` の 1,800 回分。ピークは各プロセスのワーキングセットの 3 試行中央値。

| 順番 | 方式 | 本数 | 中央値 µs | p95 µs | ピーク MiB |
|---|---|---:|---:|---:|---:|
| A 先 | 旧 C++ | 1 | 2.475 | 4.288 | 41.23 |
| A 後 | CueRuntime | 1 | 2.725 | 4.579 | 41.86 |
| A 先 | 旧 C++ | 100 | 169.536 | 272.411 | 46.28 |
| A 後 | CueRuntime | 100 | 182.580 | 252.495 | 46.79 |
| A 先 | 旧 C++ | 1,000 | 1,685.244 | 2,133.740 | 53.71 |
| A 後 | CueRuntime | 1,000 | 1,855.049 | 2,256.140 | 54.43 |
| B 先 | CueRuntime | 1 | 2.655 | 4.379 | 41.90 |
| B 後 | 旧 C++ | 1 | 2.464 | 3.767 | 41.20 |
| B 先 | CueRuntime | 100 | 183.227 | 284.721 | 46.86 |
| B 後 | 旧 C++ | 100 | 166.520 | 225.724 | 46.16 |
| B 先 | CueRuntime | 1,000 | 1,836.315 | 2,227.330 | 54.43 |
| B 後 | 旧 C++ | 1,000 | 1,698.489 | 2,196.220 | 53.76 |

初回ビルドは A で旧 C++ 11.94 秒、CueRuntime 14.45 秒。B で CueRuntime 14.15 秒、旧 C++ 12.14 秒。
1,000 本の中央値は CueRuntime が 8.1〜10.1% 長かった。旧 SDK と現行 SDK の機能差も含む。
計測ログはローカルの `out/r281/TrialA`、`out/r281/TrialB` と `out/r281/timing.log` に保存した。

### 同一 SDK での切り分け

別の検証用コピーで現行 SDK（ABI 25）の登録入口とリンク対象を固定し、比較用 DLL の Behaviour だけを
[旧版の手書き C++](../../Tools/CueRuntimeMigration/Tests/Fixtures/Legacy/Samples/RotateCube/Source/RotateCube.cpp) と
CueRuntime の生成物で入れ替えた。通常の開発経路には旧方式を追加していない。
前の計測と同じ条件で 36 回取得し、全試行で生成 Scene、ツール、ABI、最終回転を照合した。

| 実行順 | 手書き C++ 中央値 / p95（ms） | CueRuntime 中央値 / p95（ms） | 中央値の差 |
|---|---:|---:|---:|
| CueRuntime が先、1,000 本 | 1.808 / 2.234 | 1.861 / 2.251 | +2.9% |
| 手書き C++ が先、1,000 本 | 1.810 / 2.243 | 1.871 / 2.474 | +3.4% |

同一 SDK で残った差は 1,000 本で約 0.053〜0.061 ms。差を生じた命令までは特定していない。
結果は `out/r281/controlled.log` と同フォルダーの `Control-tracy`、`SourceCpp-tracy`、`CppFirst-tracy`、`GeneratedSecond-tracy` に保存した。

### 旧方式撤去後の Visual Studio 実機再検証

2026-12-27、Windows x64、Visual Studio Community 2026（18.13.12514.329）。Editor とゲームはともに Debug。
現行作業ツリーの ProjectTool で RotateCube から検証専用の `VS281R` を新規作成し、
[`RotateCube.cs` の検証手順](../../Tools/CueRuntimeMigration/Tests/Debug/README.md#visual-studio-と-cueeditor-の実機試験) を実行した。
全試行で同じ CueEditor と Visual Studio を使い、手動アタッチは行っていない。

| 試験 | 観測結果 |
|---|---|
| Debug Play の自動アタッチ | `CuePlayHost.exe`（PID 31264）で `Start()` の 15 行目と最初の `Update()` の 21 行目に停止 |
| F10 | 15→16 行、21→22→23 行と進み、ローカルの `this.m_count` が 0 から 1 に変化 |
| 例外の発生位置 | 通常のブレークポイントを解除後、3 回目の更新で `cue::Error` が発生。Visual Studio は 25 行目で停止し、`m_count` は 3。続行後の Editor も `RotateCube.cs(25): VS281 controlled exception` と表示 |
| 例外を除いた再ビルド | 別の子プロセス（PID 14348）で修正後の 24 行目に停止。続行後は Game View で回転し、前のエラー表示が消えた |
| 異常終了からの復帰 | 親 PID 39796、起動時刻、プロジェクト ID、読み込み済みの `CueGame_VS281R.dll` を照合して PID 14348 だけを強制終了。Editor が `Play process exited: 4294967295` を表示して編集状態に復帰 |
| 再 Play と再接続 | 通常 Play で Y 回転が 57°→15° に変化。停止後の Debug Play（PID 37936）でも 24 行目に停止し、続行後は −60°→−12° に変化。どちらも旧エラーが消え、停止後は編集値の 0° に復帰 |

別途、CDB で `Callback.cs` の 18 行目と 21 行目のブレークポイント、21 行目の例外、捕捉後の終了コード 0 を確認した。
今回の対象は CueRuntime から変換したネイティブコードの Debug 構成。最適化ありの行対応は対象外。

## 配布 SDK と Hub の最終統合試験

2026-12-27、Windows x64。作業ツリーから [配布スクリプト](../../Tools/Packaging/Engine/New-EnginePackage.ps1) を使い、
`CUE_DISTRIBUTION_BUILD=ON`、Development、`-AllowDirtyLocal` で生成した。版は `0.1.0-preview.60`、
Build ID は `b7bd03cc9752a8a61fe2d5677f605ae23db6fb87-dirty`。この試験専用の鍵で署名した。
ZIP は 256,129,255 バイト、SHA-256 は `99303b669044337d826bb4e0dc07cac8f4f40eb0f19cecf90f55a95eee3c5193`。
公開版と混同しないよう、Hub の登録情報、信頼するテスト公開鍵、導入先を検証用に分離した。

| 操作 | 実測結果 |
|---|---|
| ローカル導入 | Release ビルドの Hub で、ZIP の選択を自動化した試行と、別の空の環境で「インストール → リストに追加 → パッケージから導入」からファイルを選択する試行を実施。両方で導入完了、管理用の受領情報を確認し、展開後の 1,202 ファイル、719,799,986 バイトが全件 ZIP と SHA-256 一致 |
| 新規作成と編集 | Hub から方式を選択せずに ShipCube を作成。`scriptMode=cue-runtime`、`EmptyBehaviour.cs` と登録表を確認。「Editor で開く」から Cube と RotateCube.cs を追加、ビルド、割り当て、保存。Editor と Visual Studio の CMake キャッシュは導入先 SDK を参照 |
| Play と Debug Play | Development の Game View で回転、停止で編集時の 0° に復帰。Edit Source で Visual Studio を開き、ゲームを Debug に変更。未ビルドから Debug Play で自動ビルド・接続し、`CuePlayHost.exe`（PID 12500）で `RotateCube.cs` の Update 13 行目に停止。F9 で解除、F5 で続行後に回転、停止で 0° に復帰 |
| Windows 製品 App | Editor の Build Game で Windows x64 Release を生成。Run Game で起動し、Editor 終了後も回転。App の 13 ファイルだけを別の場所にコピーして単独起動し、回転と終了コード 0 を確認。App にゲーム DLL、C# ソース、PDB はなく、実行中のモジュールにもゲーム DLL と CLR はなかった |
| 旧プロジェクトの移行 | Preview 52 の ProjectTool で作成した旧 C++ の RotateCube を配布 SDK の Migrate.ps1 で調査し、別フォルダへ退避・移行。既知の 1 型を C# に移行し、Scene はハッシュ一致。旧版と同じ Project ID で Hub へ追加し、新 SDK の Play で Rotate 有効、速度 90°/秒、Y 角の変化を確認 |
| 復旧 | Restore.ps1 で新しいフォルダへ復旧。元・退避・復旧の全 10 ファイルのハッシュ一致。移行版と同時に Hub に登録し、復旧版は Preview 52 の Editor が開いた。旧 C++ の Play でも同じ設定と回転を確認。起動後も全 10 ファイルの内容は不変。ローカル用の CMakeUserPresets.json は別途再生成された。移行・復旧の両方でゲーム DLL と静的ライブラリを生成 |
| 誤った切り替え | 旧プロジェクトのコピーで版だけを新 SDK に合わせると、native-cpp 指定と方式未指定の両方で CMake が `CueRuntime migration required` と診断し停止 |

[配布 SDK の自動検査](../../Tools/Packaging/Engine/Validation/Program.cs) に、C# 変換器と移行・復旧ツールの存在、
VisualStudioBridge の bin / obj 除外を追加し、実 ZIP で合格。Hub の実 SDK 試験を含む 322 項目、WPF 試験、
配布契約の 37 項目、移行・復旧試験も合格した。

この PC では Jolt 5.5.0 の vcpkg の一覧ファイルが欠けていた。同じ ABI のキャッシュと 317 ファイルのハッシュを照合後、
一覧をローカルで復元してパッケージを生成した。Hub のビルドには既存の依存物と .NET SDK 11.0.101 を使い、
ターゲットは .NET 10 のまま維持した。指定 SDK 10.0.403 は未導入。Hub Setup の導入、公開用鍵、オンライン配信、
別 PC での実行はこのローカル試験に含めていない。
