# #287 ナビメッシュと移動

## 制作手順

1. CueEditor で `Samples/Navigation/Navigation.cueproj` を開く。床・壁・Agent・カメラがある。
2. Agent の Inspector の Navigation で歩行半径、身長、許容段差、傾斜、移動速度、目的地を調整する。平面図の青線が歩行可能区画、橙線が目的地までの経路。目的地はワールド座標。
3. Floor は歩行面、Wall は障害物。どちらもローカルの半サイズに親を含む Transform を適用する。Wall の Z Scale を 12 にすると通路が分断され、到達不能になる。2 に戻すと再計算する。
4. 保存して再度開き、Play または Windows App で中央の壁を迂回することを確認する。A と D で目的地を左右に変更、Space で停止。Agent の原点は足元に置く。表示用の Cube は子の AgentMesh にしている。

## 実行契約

- Scene v24、Prefab v17 の `navigation.settings` に制作値を保存する。旧 Scene は変更不要。スクリプトを使わない場合は「開始時に移動」を有効にする。
- CueRuntime の `NavigateTo(x, y, z)`、`StopNavigation()`、`HasArrived()`、`IsUnreachable()` を使用できる。`NavigationStatus()` は 0 停止、1 要求済、2 移動中、3 到着、4 到達不能。Script 更新後の PostUpdate で経路を処理し、親の逆変換で移動位置を Local に戻す。
- Recast が床の上面をタイル化し、障害物と歩行半径を差し引く。DetourTileCache を通して NavMesh を作り、Detour の完全な経路だけを DetourCrowd で追従する。歩行半径、身長、段差、傾斜の組み合わせ単位で地形を共有する。

## #300 地形と接続

- Scene v26 の `navigation.options` で接続グループ、入力形状、リンクの種類、双方向、有効状態を保存する。接続グループ 0 は従来どおり Scene の実体ごとに独立する。Scene をまたぐ場合は、両側の床、障害物、リンク、Agent に同じ非ゼロのグループを指定する。移動先には Agent がいなくてもよい。
- 歩行面は Box の上面、静的な Model の選択区画、三角形の地形、Collider を指定できる。球とカプセルは三角形化する。障害物はワールド軸に沿う外接箱で評価するため、回転した細長い形状では実際より広く通行を制限することがある。リンクの始点には Object のワールド位置、終点には目的地、接続距離には半径を使う。Jump、Ladder、Door は経路の接続種別で、専用のアニメーションは含まない。
- Inspector で対象グループをプレビューする。外部で Model を差し替えた場合は「プレビューを更新」を使う。Bake は Scene で最初の有効な Agent の体格とグループを使い、Agent がいない場合は最初の有効な歩行面と既定体格を使う。Scene を保存すると `navigation.bake` に最大 4 MiB の復元データを格納する。製品 App は AssetPack の Scene から同じデータを取得する。
- 単一 Scene の復元時は入力形状と体格を照合する。内容が古い場合や異なる体格の場合は実行時に生成する。複数 Scene がつながる場合は境界を含めた配置から生成し、同じタイル格子を使える間は変更された部分だけを再構築する。
- Job へ渡すデータは World の参照を含まない。Worker が 0 の場合は同期実行する。処理中は Agent をその場に止め、Scene 世代と変更番号が一致する結果だけを採用する。地形が連続で変化し続けると、最新の計算が完了するまで移動が保留になる。扉の開閉など、通行状態が変わった時点で障害物を更新する使い方に向く。

## Scene をまたぐサンプル

1. `Samples/NavigationLinks/NavigationLinks.cueproj` を開く。起動 Scene は `Content/Scenes/Bridge.cuescene`。Walker の Traverse に `Annex.cuescene` を割り当ててある。
2. Play または Windows 製品 App で開始すると、Traverse が Annex を追加し、グループ 17 の床に向けて一度だけ移動を要求する。追加先の Gate が Collider で通路をふさぎ、1 秒後に Z 方向へ移動する。
3. ログの `NavigationLinks.requested` → `NavigationLinks.blocked` → `NavigationLinks.open` → `NavigationLinks.arrived` を確認する。Walker は Jump、Ladder、Door を通り、追加先の上段の目的地 (9, 1.5, 0) 付近に着く。

## 回帰試験

`Cue.Navigation.Route` は経路、追従、再要求と遮断を調べる。`Cue.Navigation.Session` はゲームの移動と復旧、グループ分離、Bake の保存・再読込、Worker 0 本と 1 本の動作、再構築要求の取消、Session 破棄を検査する。`CueScriptPlayTests --navigation-links <CuePlayHost.exe> <NavigationLinksGame.dll> <Bridge.cuescene>` は Play と Debug Play で追加 Scene の公開、ログの順序、Walker の到着位置を照合する。

## SDK 統合時の追加検証

Play、Debug Play と Windows 製品 App で中央の壁を迂回し、目的地に到着した。製品版では直線から約 1.73 m 横に外れた経路を記録した。経路の遮断と解除の反復は自動試験で確認した。
