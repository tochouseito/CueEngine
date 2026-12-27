---
title: 制作例を開いて製品アプリにする
sidebar_position: 3
---

[最初のアプリを作る](./first-app.md) の後は、同じ手順で SDK に付属するサンプルを試せます。対象は Samples ディレクトリを含む M26 対応 Windows x64 SDK です。以前の公開版には収録されていません。

## サンプルを選ぶ

インストールした SDK の **Samples** を開き、試したいフォルダを丸ごと作業用フォルダにコピーします。CueHub の「追加」でコピー先の .cueproj を選び、コピー元と同じ SDK を指定します。インストール先で直接編集すると、SDK の削除時に制作内容も失われるおそれがあります。

最初に Editor がコピー先で CMake の設定を生成します。**Script → Build Scripts** が完了してから **Play** を押します。入力を試すときは Game View をクリックします。

| フォルダ | 操作と結果 |
|---|---|
| RotateCube | Build Scripts 後に Play すると Cube の回転を確認できます。 |
| GameUI | UI Editor で HUD をドラッグします。保存して開き直し、Game View の比率を変更してからボタンやスライダーを操作します。 |
| TriggerCrossing | 左右の Trigger を横切ると Player が右の目印と同じ高さになります。First の通過検出を無効化すると高さが変わります。 |
| Navigation | Agent が壁を避けてゴールへ進みます。到着後に A キーで出発地点を指定します。 |
| NavigationLinks | 別のシーンにある扉の開閉で経路が変わる様子と、ジャンプや梯子で段差を越える様子を確認します。 |
| AnimationController | 同じ Controller を使う 2 体で、2D ブレンド、割り込み、個別の再生状態を比較します。 |
| SpatialAudio | WASD で音源、矢印キーで聴取位置を変えます。Q で向きを反転すると左右が入れ替わります。 |
| Locomotion | モデルのアニメーション編集を開き、速度とブレンドの境界を動かしてからプレビューして保存します。 |

## Material とテクスチャを変える

1. Locomotion で Marker.cuemat を編集します。ベースカラーを変えて「シーンでプレビュー」を押し、同じカメラで元の色と比較します。
2. テクスチャを使うときは、カラーと発光には sRGB、法線・遮蔽・金属と粗さにはリニアの 2D テクスチャを指定します。マテリアルグラフではマップから同じ色空間の入力へ接続します。入力を右クリックすると切断します。
3. 葉などの切り抜きには Masked を選び、アルファしきい値を調整します。色と透過を確認して「適用」で保存します。プレビューだけでは Play と製品に変更を持ち越しません。
4. Windows / x64 の製品ビルドを実行します。Cook で選ばれた内容と前回との差分は、ビルドのキャッシュにある AssetCookReport.tsv で調べられます。変更がない場合は unchanged、元データの変更は source、参照先の変更は dependency、変換条件の変更は settings です。
5. App フォルダ全体を別の場所へコピーし、ゲームを起動します。DLL、フォント、ライセンス、アセットパックも製品の一部です。

## 作業中に困ったとき

- Game View が空なら、起動 Scene の Camera と Start 内の SetMainCamera の指定先を確認します。
- スクリプトが見つからない場合は ScriptSources.cueide の登録と Build Scripts の成功を確認します。接続中のデバッガーを停止してから再ビルドします。
- モデル再取り込みで source_node_missing が出た場合は、元のノードが消えていないか調べます。編集を残す場合は元のノードを復元し、別の ID へ自動で付け替えないようにします。
- 旧 C++ プロジェクトの移行には SDK の Tools/CueRuntimeMigration/README.md を使用します。元の SDK とプロジェクトを残し、Migrate.ps1 で別の移行先とバックアップを指定します。manual-required の項目は手作業が必要です。復旧は Restore.ps1 で別の空の保存先を選び、元の SDK を割り当て直します。

自作サンプルの利用条件は SDK の Licenses/CueEngine-MIT.txt、同梱フォントとライブラリの利用条件は Licenses/THIRD_PARTY_NOTICES.md と個別の許諾文で確認できます。
