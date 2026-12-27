# NavigationLinks

Bridge を開き、Navigation Inspector で Bake して Scene を保存します。再読込直後の Walker は経路を要求していません。
Play 開始時に Traverse が Annex を追加読み込みし、Walker に一度だけ上段への移動を指示します。
どちらの Scene でも接続グループは 17 です。

1. 右側の通路がふさがっている間は Walker が出発地点で待機します。
2. Annex の Gate が約 1 秒で開きます。経路が再探索され、Walker が Jump、Ladder、Door の順に進みます。
3. Walker は上段の X=9、Y=1.5、Z=0 に到着します。

各リンクは移動可能な区間を指定します。ジャンプ中の演技や梯子の登攀アニメーションはこのサンプルには含みません。
単独の Scene の Bake は異なる接続先を含む経路網に流用しません。Annex が加わると実行時に両方から計算します。
