# MaterialParameters

Script ABI 32 対応の CueEngine で [MaterialParameters.cueproj](MaterialParameters.cueproj) を開き、Build Scripts を実行してから Play を開始します。

左右の板は同じ [Glow.cuemat](Content/Materials/Glow.cuemat) を参照しています。右は比較用です。

- 左は 2 秒かけてシアンの発光マスクが横切ります。次の 1 秒は設定を解除し、右と同じオレンジ色に戻ります。
- Game View にフォーカスを移し、Space を押すと左の発光強度だけが 0.25 秒間上がります。
- [Glow.cs](Source/Glow.cs) では、スロット 0 の `SweepPosition`、`GlowColor`、`GlowIntensity` を更新します。強度を解除すると、ノードの初期値 0.2 より優先される材質の保存値 0.8 に戻ります。

Windows App も同じプロジェクトからビルドできます。変更した値は Scene や材質ファイルに保存されません。

## 斜めに走る光沢と残光

Assets から [Scenes/Sweep.cuescene](Content/Scenes/Sweep.cuescene) を開き、Play を開始します。起動シーンの Glow は14命令、Sweep は関数展開後の上限にあたる32命令です。Windows App で確認するときは、`MaterialParameters.cueproj` の指定を `startupScene=Scenes/Sweep.cuescene` に変更し、プロジェクトを開き直してビルドします。

[Sweep.cuemat](Content/Materials/Sweep.cuemat) を選び、Inspector の「マテリアルグラフ」を開くと接続を確認できます。

1. Rotator で中心を基準に UV を傾け、Panner の Time にスクリプトの `SweepPosition` をつなぎます。値を 0 から 1 まで進めると光沢が左から右へ動きます。
2. Channel で取り出した X 成分から、SmoothStep で残光の境界を、Abs と Power で白い帯の形を作ります。
3. Time と Sin で帯の明るさを変え、シアンの残光と加算して Emission に渡します。Space の強調と自動解除は Glow と同じです。

## ノードの入力

| ノード | 入力順 | 動作 |
|---|---|---|
| SmoothStep | Min、Max、Value | 2つの境界の間を滑らかに補間。境界が同じならその値以上で 1 |
| Power | Base、Exp | 成分ごとにべき乗。指数 0 は 1、それ以外で底が 0 以下なら 0 |
| Panner | UV、Speed、Time | UV に速度 × 時刻を加算。自動で流すには Time ノードを接続 |
| Rotator | UV、Pivot、Rad | Pivot を中心にラジアン単位で回転 |
| UV Transform | UV、Scale、Offset | 成分ごとに拡大縮小し、平行移動 |

UV・速度・中心・倍率・移動量には 2 成分の Constant または Parameter を使います。時刻と角度は 1 成分です。ノードの数と関数展開後の GPU 命令数はグラフ上部に表示されます。上限を超えた場合は、同じ入力を複数のノードから参照するなどして共通の計算をまとめてください。

## テクスチャを透明度のマスクにする

1. ブレンドモードを Masked または Translucent にします。Opaque は透明度で切り抜きません。
2. UV → UV Transform → Texture の UV 入力をつなぎ、画像を割り当てます。必要に応じて Panner や Rotator を間に入れます。
3. Texture → Channel で R・G・B・A のいずれかを選び、1成分の結果を Opacity に接続します。「シーンでプレビュー」で確認してから適用します。

Opacity は Base Color 画像のアルファを置き換え、材質またはオブジェクトの色のアルファを掛けた値が最終的な透明度になります。未接続なら従来どおり画像のアルファを使います。Masked はアルファしきい値で判定し、Translucent は合成に使います。影と選択の輪郭を揃えるため、Opacity の計算には World Position、World Normal、Fresnel を接続できません。これらは色や発光には使えます。
