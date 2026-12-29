# GameUI

[GameUI.cueproj](GameUI.cueproj) を CueEditor で開き、スクリプトをビルドして Play を開始します。Game View に、装備状態、剣の装備ボタン、威力スライダー、ゲージが縦に並びます。Game View をクリックすると入力を受け取れます。

左下のシアンの枠、横線、半透明パネルと装備状態は [Hud.cs](Source/Hud.cs) から毎回描きます。
右下には [Panel.png](Content/Images/Panel.png) の四辺を 10 画素ずつ残した NineSlice パネルがあり、その上に半透明の菱形と輪郭を重ねています。
威力を変えると、同じ画像を 30 度回転したマーカーが左右に移動します。Canvas の Hud にある **HUD texture** で 2D テクスチャを差し替えられます。
装飾の部分をクリックしても背景の入力は届きます。配色や線幅は [ゲーム用 UI の API](../../Engine/Source/CueRuntime/Compiler/EngineApi.md#画面上の装飾とスタイル) を参照してください。

## 画面を編集する

1. Play を停止し、**表示 → UI エディター** を選びます。
2. 解像度のリストで 1920 × 1080、1024 × 768、1080 × 1920 を切り替え、配置の変化を確認します。
3. Hierarchy で Canvas を選び、Inspector の Game UI で子の並べ方や間隔を変更します。Free にすると、UI エディター上で要素をドラッグして移動できます。選択した要素の右下の四角で拡縮できます。
4. **＋追加** で要素を増やします。Canvas を選択していると子として、それ以外の UI 要素を選んでいると同じ親の下に追加します。親の変更は Hierarchy で行います。
5. シーンを保存して開き直します。Canvas の Hud スクリプトに Inspector で設定した Object 参照が残っていることを確認できます。

## 操作と入力設定

| 操作 | 結果 |
| --- | --- |
| 装備ボタンまたは E | 装備状態と表示文言を切り替えます。 |
| スライダーのドラッグ | 威力とゲージが連動します。 |
| UI の外をクリック | 押下時点の横位置で威力を変更します。ボタンのクリックは背景へ伝わりません。 |
| Tab / Shift + Tab | ボタンとスライダーの間でフォーカスを移動します。 |
| Enter / Space | フォーカス中のボタンを実行します。 |
| 左右キー | フォーカス中のスライダーを 5 % ずつ変更します。 |
| B | 装備キーを J に変更し、プレイヤー 1 の設定に保存します。再 Play 後も J が有効です。 |
| R | プレイヤー 1 の変更を削除し、既定の E に戻します。 |

[Hud.cs](Source/Hud.cs) は [Hud.cuescene](Content/Scenes/Hud.cuescene) の Object を Inspector の参照欄で受け取ります。装備状態を変更したときは `SetUiText` でラベルを更新し、毎フレーム `UiValue` と `SetUiValue` でスライダーとゲージをつなぎます。背景クリックには `Input.HasPointerPress()` が真のときだけ `Input.PointerPress()` を使います。

プロジェクトの既定入力は [InputSettings.cueinput](Content/InputSettings.cueinput) にあります。Play と製品 App の保存先は分かれています。B で変更した後に製品 App を初めて開くと、既定の E で始まります。
