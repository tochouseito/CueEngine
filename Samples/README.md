# CueEngine の制作サンプル

M26 の変更を含む Windows x64 SDK と CueRuntime を使います。開発版での検証対象は 0.1.0-preview.60 を基にしたローカルビルドです。公開済みの同番号の SDK には今回の変更が含まれません。

## 最初に開く手順

1. CueHub から該当 SDK をインストールします。サンプルごとにフォルダを丸ごと、書き込み可能な作業用フォルダへコピーします。SDK のインストール先では編集しません。
2. CueHub の「追加」でコピー先の .cueproj を選び、同じ SDK を割り当てて CueEditor を開きます。Visual Studio 2026 の C++ デスクトップ開発、Windows SDK、CMake 4.2 以上、PowerShell 7.4 以上を用意します。
3. Script メニューで Build Scripts を実行します。Game View を開き、Play 開始後にビュー内をクリックします。終了すると編集時の内容に戻ります。
4. デバッグ時は構成を Debug にし、Open Visual Studio で C# ファイルを開き、実行文にブレークポイントを置いてから Debug Play を押します。停止時に自動生成された C++ を書き換えないでください。
5. 製品アプリは Windows / x64 を指定し、起動 Scene と表示名を確認してビルドします。Build/Windows/x64 の構成別ディレクトリにある App 全体を使います。アセット、フォント、DLL、ライセンスも必要です。

| コピーするフォルダ | 確認する内容 |
|---|---|
| RotateCube | 基本の Scene、メインカメラ、回転、エフェクト |
| TriggerCrossing | 連続検出、レイヤー、無効なオブジェクト、1 Tick の複数接触 |
| [CameraAim](CameraAim/README.md) | M29 の移動カメラで照準・命中点・ロックオン枠を検証します。#326 までのカメラ API を含む SDK が必要です |
| [PrefabPool](PrefabPool/README.md) | M30 の事前生成・増設・枯渇・返却・再貸出を確認します。Script ABI 39 以降が必要です |
| [TimelineFlight](TimelineFlight/README.md) | M31 の秒・距離の演出を使い、敵編隊、カメラ、BGM、Effect を Play と Windows 製品 App で照合します |
| GameUI | 日本語 HUD、多角形、回転画像、NineSlice、入力、画面比率、プロファイルの保存 |
| [MaterialParameters](MaterialParameters/README.md) | 共有マテリアルの発光色と強度を片方の板だけで動かし、保存値へ戻す |
| SpatialAudio | 左右定位と距離減衰、Mixer、消音と再生 |
| Navigation | 障害物の迂回と目的地の変更 |
| AnimationController | 同じ Controller を共有する 2 体で 2D ブレンド、割り込み、独立した再生状態を確認します |
| NavigationLinks | 別 Scene の扉による遮断と再探索、ジャンプ・梯子による段差の通過を確認します |
| Locomotion | 10秒周期で速度が 0→4→0 m/s と変化し、Idle・Walk・Run を往復します。下段は独立再生の比較用です |

## 編集例

- Locomotion の Marker.cuemat を開き、Base Color を変更してシーンでプレビューします。「適用」で保存後、開き直して Play します。マテリアルグラフの入力は色空間を区別します。カラーと発光には sRGB、法線や遮蔽にはリニアの 2D テクスチャを指定します。
- 参照を更新したら次のビルドの AssetCookReport.tsv を確認します。source は内容変更、settings は変換条件の変更、dependency は参照先の変更、unchanged は同じ Pack の再利用を表します。AssetDatabase.db は再生成できるキャッシュです。
- 旧 C++ プロジェクトは作業コピーを作成し、SDK 内の Tools/CueRuntimeMigration/README.md の対応範囲を確認してから移行します。元の SDK とバックアップを保持し、失敗時は Restore.ps1 で別の空のフォルダに戻します。
- Game View が空なら Camera と SetMainCamera、スクリプトが見つからなければ ScriptSources.cueide と Build Scripts の構成、Cook が止まる場合はログに表示される参照先 ID と元ファイルを確認します。

サンプルの自作コードと自作データは SDK の Licenses/CueEngine-MIT.txt に従います。フォントと同梱ライブラリの条件は Licenses/THIRD_PARTY_NOTICES.md および各許諾文を参照してください。
