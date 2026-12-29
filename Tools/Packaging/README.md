# Engine / Hub の配布

Version の正本は `Engine/Version.json` と `Tools/CueHub/Version.json`。
Hub は .NET 10 / WPF、配布 Engine は Development / x64 とする。
SDK はゲームを Source からビルドする。Visual Studio / Windows SDK / CMake に加え、CueRuntime の C# 変換には PowerShell 7.4 以上が必要。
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
`-SkipBuild` は既に作成した専用配布 Tree の再梱包用で、通常の Debug Tree は使えない。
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
3. Debug の `-AllTests` と、Development SDK の `New-EnginePackage.ps1 -PrepareOnly` を並列実行する。
4. Debug の実行ファイルを引き継ぎ、通常試験と `Cue.RotateCube.*` の各試験を別の Windows Runner で実行する。CTest の設定は各 Runner で生成し直す。試験名の一覧と実行結果を照合し、従来の RayScene・Audio.Endpoints の機器非対応時（終了コード 77）だけ Skip を許す。
5. 全試験成功後、公開 Job が Tag の参照先、梱包 Job の Manifest Hash、Commit、ZIP または各 Part を検証し、署名して公開する。Hub 単独の Tag では Engine の Job は実行しない。

GitHub Actions は別 Tag のキャッシュを参照できないため、既定 Branch の依存定義や Engine の Version 更新時に
[`Warm CueEngine vcpkg cache`](../../.github/workflows/vcpkg-cache.yml) を実行する。同じ Workflow を既定 Branch から手動実行してもよい。
初回や Branch と Tag の同時更新時はキャッシュが間に合わず、依存物を通常どおり準備することがある。
キャッシュには vcpkg のバイナリだけを保存し、Job 間の一時成果物は保持期間を 1 日に設定する。
成果物の期限切れ後に公開を再試行する場合は全 Job を再実行する。既に公開した Tag は再利用しない。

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
