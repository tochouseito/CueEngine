# M26-11 アニメーションエディター（#285）

## 操作

1. モデルに複数のアニメーションクリップを取り込み、Scene または Prefab の Mesh で「移動アニメーション」を有効にする。
2. 「アニメーションエディター」を開き、Idle・Walk・Run の各ノードを選択してクリップを割り当てる。さらに速い動作は「高速側に状態を追加」で最大 5 状態まで追加できる。追加状態はクリップ名で表示する。
3. しきい値は m/s で指定する。加速時は矢印の上の速度以上、減速時は下の速度未満で遷移する。例えば Walk への開始速度 0.5、復帰速度の比率 0.8 なら、0.5 で歩き始め、0.4 未満で待機に戻る。条件は両方向で昇順とする。
4. 遷移時間は共通値または遷移先で個別に設定する。進行中の遷移が完了した時点で直近の入力速度を評価する。1 回で複数状態を飛び越せる。
5. Blend Tree の位相同期を有効にすると、Walk と Run が同じ歩行周期の位置で合成される。歩行と走行の影響度を別々に指定し、合成比を正規化する。しきい値の中間で重み 1 と 3 なら、遷移後の Walk は 25%、Run は 75% になる。
6. Speed スライダーで Scene View の姿勢と現在ノード、歩行・走行の割合とクリップ遷移の進捗を確認する。再生時間、プレビュー速度、一時停止は保存されない。Play 中は子プロセスから届いた姿勢を読み取り専用で表示する。

## 保存と実行

- 設定はモデルのクリップ番号を参照し、Scene の Mesh または Prefab 内の Mesh が所有する。アニメーションクリップ本体を複製しない。旧設定の `mesh.locomotion` と `/sync` は継続して読める。拡張フィールドがあるときは `/graph:` を追加し Scene v24 / Prefab v17 を使う。Undo／Redo と製品 App の Cook は既存の Scene 経路を通る。
- 一次元の速度による移動状態専用。任意条件の遷移グラフや独立ファイルへの書き出しは対象外。位相同期する組は Walk と Run の 2 本。Play 中はレンダー用のクリップ番号から状態を特定するので、複数ノードに同じクリップを指定した場合に同一姿勢を区別できない。
- CueRuntime では Speed に正の m/s または 0 を渡す。下記のように Inspector 用のパラメーターを C# で定義できる。負の値、非有限値、移動グラフを持たない Object はエラーになる。

```csharp
using Cue;

[Script("game.Motion", "Motion", 1)]
public sealed class Motion : Behaviour
{
    [Property("speed", "Speed", 0.0, 12.0)]
    private float speed = 1.5f;

    protected override void Update()
    {
        SetAnimationSpeed(speed);
    }
}
```

## 確認

- `Cue.Scene.RenderComponents` で旧 Scene、拡張 Scene と Prefab の保存・読込、0 → 1.75 → 5.0 → 4.1 → 3.9 → 0 m/s の遷移、重みと無効入力を確認。
- `Cue.Editor.Application` のアニメーション項目で再読込後も編集設定が一致することを確認。
- `Cue.Editor.Ui` では ImGui の Inspector 操作でグラフを開き、試験再生した姿勢を Snapshot に適用、追加ノードの Undo、位相同期への切替と Play 中の上書き禁止を確認。
- `Engine/Tests/EditorHost/Fixtures/Actors/Locomotion.cueproj` は起動時の移動入力を C# の SetAnimationSpeed へ渡す。テスト用ネイティブ部は入力速度の生成と記録を担当する。
- `CueScriptPlayTests --locomotion <CuePlayHost.exe> <LocomotionCheckGame.dll> <Locomotion.cuescene>` にすべて絶対パスを渡す。Visual Studio 2026 の x64 Debug で生成した実 DLL を読み込み、Play と Debug Play それぞれで Idle → Walk → Run → Idle と遷移途中の描画用 Snapshot を確認。歩行 0.5、走行 3.0、入力速度 1.5 m/s のとき両方で Run の割合は 0.400。Debug Play はテスト用デバッガーを接続して再開した。製品 App の実画面はこの試験とは別に確認する。

## SDK 統合時の追加検証

SDK の [Locomotion](../../Samples/Locomotion) はテスト専用ネイティブ部を使わず、C# で速度を 0 → 4 → 0 m/s と変える。Windows x64 Development の製品 App で 30、90、150、291、450、568 フレームの画面を取得し、加減速中の姿勢を確認した。編集対象は速度1軸で Idle・Walk・Run と追加5点まで。
