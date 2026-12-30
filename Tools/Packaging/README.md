# Engine / Hub の配布

Version の正本は `Engine/Version.json` と `Tools/CueHub/Version.json`。
Hub は .NET 10 / WPF、配布 Engine は Development / x64 とする。
ゲームのコードはプロジェクトからビルドする。Visual Studio / Windows SDK / CMake に加え、CueRuntime の C# 変換には PowerShell 7.4 以上が必要。
Toolchain 本体、Microsoft Debug CRT、PIX Tool は同梱しない。

## ローカル生成

秘密鍵は Repository 外で管理する ECDSA P-256 PEM を使う。
署名対象は Manifest の元 Byte 列、署名形式は SHA-256 / P1363 とする。
公開鍵は Hub に同梱し、自己申告されたダウンロード先の鍵を信頼しない。

```powershell
pwsh -NoProfile -File Tools/Packaging/Engine/New-EnginePackage.ps1 `
    -SigningKeyFile C:/Private/publisher-private.pem `
    -OutputDirectory C:/Output/CueEngine-0.1.0-preview.1

pwsh -NoProfile -File Tools/Packaging/Hub/New-HubPackage.ps1 `
    -SigningKeyFile C:/Private/publisher-private.pem `
    -TrustedPublisherKeyFile C:/Private/publisher-public.pem `
    -OutputDirectory C:/Output/CueHub-0.1.0-preview.1
```

出力先は未作成の Directory に限定する。Engine は公開時に clean checkout を要求する。
作業中のローカル試験だけ `-AllowDirtyLocal` を指定でき、その Build ID は `-dirty` を含む。
`-SkipBuild` は同じソースから作成済みの専用配布 Tree の再梱包用で、通常の Debug Tree は使えない。

### Windows 製品 App のライブラリ再利用

配布 SDK は Development の Editor と、Windows x64 Release の製品用静的ライブラリを含む。
`CueGameLibraries` が製品に必要な Engine・CueRuntime・Ozz の依存を収集し、梱包時に
`Lib/Windows/x64/Release/Libraries.txt` に互換性情報と各ファイルの SHA-256 を記録する。
製品 App にはこれらの .lib をコピーしない。従来どおりゲームコードを生成・コンパイルし、Shader とアセットを Cook する。
通常の開発用ビルドでは配布用ライブラリを事前生成しない。

Editor の製品ビルドは選択した構成で再構成する。Release で SDK のバージョン・buildId、SDK と Script の ABI、
プラットフォーム、コンパイラ・ツールセット・Windows SDK、CRT・コンパイル設定、ライブラリ一式が一致した場合だけ再利用する。
Debug、Development、複数構成を同時生成する IDE、ソース版 Engine の既存経路は維持する。
不一致や欠損時は理由を Configure に出力し、Engine 全体をソースからビルドする。
SDK のソースを直接変更して検証するときは明示的に `OFF` を選択する。

Editor が生成したゲームの Preset を使う場合は、プロジェクトルートで次を実行する。

```powershell
cmake --preset cue-app -DCMAKE_CONFIGURATION_TYPES=Release -DCUE_GAME_PREBUILT=AUTO
cmake --build --preset cue-app-Release --target Cue.GameAppPackage --parallel
```

- `-DCUE_GAME_PREBUILT=OFF` でソースビルドを強制し、`REQUIRED` で再利用できない構成の生成を拒否する。変更後は `AUTO` を再指定すると既定動作に戻る。
- `CueAppLink.txt` は製品ビルドツリーに `prebuilt` または `source` を記録する。
- `New-EnginePackage.ps1 -SourceOnly` で静的ライブラリの生成と収録を省略できる。通常のタグ公開では指定しない。
Hub の `-VersionOverride` はローカル更新試験用であり、公開 Version の正本を変更する手段ではない。

Engine 出力は署名付き Manifest と ZIP、Hub は `Release/` に Setup / Full Package / Feed / 署名付き Manifest を持つ。
Engine の ZIP が 2 GiB − 1 Byte を超えた場合は、1 GiB 単位の `.zip.001` 形式へ自動分割し、Manifest v2 に各 Part の Hash / Size を署名する。
小さい SDK の Manifest v1 と ZIP 1 個は維持する。分割時の論理 ZIP は添付せず、Part を同一 Release に添付する。
ローカル Fixture は `-PartSizeBytes 1024 -SinglePackageLimitBytes 2048` のような小さい値で検証できる。
各 Part は 2 GiB 未満、最大 512 個、合計と展開容量はそれぞれ 1 TiB 以下に制限する。
大容量生成には Payload / 一時 ZIP / Part を同時に置ける空き容量が必要になる。
License / Third-party Notice は実際の Payload に対応するものを収録する。
詳細は [配布契約](../../Docs/Decisions/0021-hub-and-engine-distribution.md)、
[大容量配布契約](../../Docs/Decisions/0030-large-engine-packages.md)、
[Hub パッケージ生成](Hub/README.md) を参照する。

## Tag から公開

`.github/workflows/tagged-release.yml` は `engine-v<version>` / `hub-v<version>` の Push を受ける。
定義 Version との一致、Build / Test、署名・Hash を検証し、Draft に Asset を添付してから公開する。
Preview は GitHub Pre-release にし、既存 Tag の Release の上書きを拒否する。
Engine / Hub のいずれを公開した場合も reference-site を再生成し、署名付き静的 Catalog を更新する。

実行前に GitHub Actions Secret `CUE_PACKAGE_SIGNING_KEY_PEM` を設定する。
公開鍵はその鍵から生成し、Hub の信頼設定に同じ鍵を使う。鍵のローテーションは既存 Hub の信頼更新と合わせて計画する。
`GITHUB_TOKEN` の Release Job だけ `contents: write` を持つ。秘密鍵は一時 File として作成し、終了時に除去する。
Tag の作成・Push・実 Release 公開は明示的なユーザー操作として扱う。

### Engine 公開時の並列処理

1. Tag と Version を照合し、その時点の Commit を全 Job で使う。Hub 検証は Engine の依存準備と並行する。
2. vcpkg がキャッシュ内の各パッケージの ABI を検査し、不足分をビルドする。インストール結果と検証済み DXC を同じ実行内で共有する。
3. Debug の `-AllTests` と、Development Editor・Release ライブラリを含む SDK の `New-EnginePackage.ps1 -PrepareOnly` を並列実行する。
4. Debug の実行ファイルを引き継ぎ、回帰試験 4 組と `Cue.RotateCube.*` の各試験を別の Windows Runner で実行する。CTest の設定は各 Runner で生成し直す。試験名と分担のハッシュ、各組の実行結果を照合し、従来の RayScene・Audio.Endpoints の機器非対応時（終了コード 77）だけ Skip を許す。
   `Cue.RotateCube.*` では同じ実行で生成した署名前の SDK を照合・展開し、Release App が配布ライブラリを使用したことも確認する。
5. 全試験成功後、公開 Job が Tag の参照先、梱包 Job の Manifest Hash、Commit、ZIP または各 Part を検証し、署名して公開する。Hub 単独の Tag では Engine の Job は実行しない。

GitHub Actions は別 Tag のキャッシュを参照できないため、既定 Branch の依存定義や Engine の Version 更新時に
[`Warm CueEngine vcpkg cache`](../../.github/workflows/vcpkg-cache.yml) を実行する。同じ Workflow を既定 Branch から手動実行してもよい。
初回や Branch と Tag の同時更新時はキャッシュが間に合わず、依存物を通常どおり準備することがある。
キャッシュには vcpkg のバイナリだけを保存し、Job 間の一時成果物は保持期間を 1 日に設定する。
成果物の期限切れ後に公開を再試行する場合は全 Job を再実行する。既に公開した Tag は再利用しない。

### 回帰試験の分担と計測

公開用の Debug ビルドは、Runner の論理 CPU 数と 4 の小さい方を上限に独立した Project を並列ビルドする。
MSBuild の MultiToolTask でコンパイル枠を Project 間で共有する。この指定は Debug のビルド Step 内に限定する。

試験の登録元は CTest とし、[Invoke-ReleaseTests.ps1](Scripts/Invoke-ReleaseTests.ps1) が試験名から次の順で分担を決める。
試験番号や件数には依存しない。Fixture を含む依存先が別の組に入ると計画時に失敗する。

| 組 | 分担 |
|---|---|
| regression-views | DX12 の PostProcess、DebugViews、Filter 系（下記 2 試験を除く）、EffectParticles |
| regression-renderer | その他の Renderer と Assets |
| regression-build | Project と Script |
| regression-editor | DX12 の FilterModern と FilterMesh、Editor、EditorHost など、RotateCube を除く残りすべて |

公開試験の `CueDX12SceneRendererTests` は、WARP 指定時だけ同じ組の先行試験が保存した DXIL を再利用する。
`CUE_TEST_WARP_CACHE` に Runner の一時領域内の実行・試行・組ごとの絶対 Path を渡す。
初回、入力の変更時や Cache の読み込み失敗時は DXC で生成する。PSO と描画結果は試験ごとに作り直す。
通常のローカル実行は未指定のため、試験間で Cache を共有しない。

Engine の公開後または失敗時に `timings` Job が Actions の Summary に組別の結果と所要時間の上位 10 件を表示する。
`release-timings-<Tag>-<試行番号>` Artifact を 30 日間保存する。公開用 SDK には含めない。

| CSV | 内容 |
|---|---|
| tests.csv | 取得できた各試験の組、試行番号、試験名、結果と秒数 |
| phases.csv | 各組の計画、CTest、結果検証と、試験内の計測区間。GameAppCMake の各 Build、ProjectSwitch の操作、EmbeddedPlay のケース、SceneRenderer の初期化・各 Frame の記録と完了待ち |
| workflow.csv | 集計時点で完了した Job と Step の試行番号、成否、UTC 開始・終了時刻、秒数 |

各組の中間 CSV は `test-data-<組名>` に 1 日間保存し、再実行した組だけ置き換える。
試験開始前の失敗などで JUnit がない組は試験別集計に含まれない。Job の成否は workflow.csv で確認する。
Job と Step、試験と内部区間はそれぞれ包含関係にあり、並列 Job の時間も含めて単純合計しない。
SceneRenderer の `InitialGraph.DXC` と `InitialGraph.PSO` は初期 Graph 準備時点の累積値であり、
初期化時間に加算しない。記録区間は CPU から観測した時間で、内部の待機も含み得る。

ローカルで試験の分担だけを確認するには、試験を登録した Build Tree に対して次を実行する。

```powershell
$plan = ./Tools/Packaging/Scripts/Invoke-ReleaseTests.ps1 -Plan
$plan.Assignments.Values | Group-Object
```

本番 Authenticode 署名と配布サイトは後続 M12 の対象。Manifest 署名と Windows 実行 File の証明書は別の仕組み。

## 検証

```powershell
pwsh -NoProfile -File Tools/Packaging/Scripts/PackageCommonTests.ps1
pwsh -NoProfile -File Tools/Packaging/Scripts/TaggedReleaseTests.ps1
pwsh -NoProfile -File Tools/Packaging/Scripts/ReleaseTestPlanTests.ps1
dotnet restore Tools/CueHub.Tests/CueHub.Tests.csproj --locked-mode
dotnet run --project Tools/CueHub.Tests/CueHub.Tests.csproj -c Release --no-restore -- --engine-root C:/Source/CueEngine
dotnet restore Tools/CueHub.UiTests/CueHub.UiTests.csproj --locked-mode
dotnet run --project Tools/CueHub.UiTests/CueHub.UiTests.csproj -c Release --no-restore
```

Tag 公開 Test は GitHub を模擬し、ネットワークへ公開・投稿しない。
実 ZIP の導入、CueRuntime 変換器と移行・復旧ツールの同梱、VisualStudioBridge の bin / obj の除外、
Font / License の同梱、空 Project 作成、CLI 検証、利用中 Lease の確認は
`Engine/Validation/CueEnginePackageProbe.csproj` を使う。

```powershell
dotnet run --project Tools/Packaging/Engine/Validation/CueEnginePackageProbe.csproj -c Release -- `
    C:/Output/CueEngine-0.1.0-preview.1 C:/Private/publisher-public.pem C:/Validation/NewEngineRoot
```

第3引数は存在しない検証先を指定する。`--open-editor` を追加すると製品の ProjectService から Editor を開く。
個々の実測結果と未実施項目は [検証記録](../../Docs/Research/Hub-Distribution-Validation.md) を参照する。
