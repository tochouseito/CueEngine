# AnimationController

CueEditor で AnimationController.cueproj を開き、Play すると上段のマーカーが 5 秒周期で変化します。下段は同じ Controller 定義を共有し、別の再生状態で待機します。

| 経過 | 上段の動作 |
| --- | --- |
| 0 ～ 0.5 秒 | Idle |
| 0.5 ～ 1.4 秒 | Move。Walk 60% と Run 40% を合成 |
| 1.4 ～ 2.2 秒 | Move。Run 100% |
| 2.2 ～ 3 秒 | 方向を変え、Run 20% と Idle 80% を合成 |
| 3 秒以降 | Gesture を一度要求し、再生位置が 75% に達すると Idle へ復帰 |

Source/Motion.cs が Float の Direction・Speed、Int の Mode、Bool の Ready、Trigger の Gesture を設定します。状態を切り替える条件と遷移時間は Scene 内に保存しています。上段を選択し、Animation Editor で編集してください。Content/Animation フォルダの Controller 定義は別の Scene でも選択できます。Editor で定義を編集して Scene を保存すると共有ファイルを更新します。すでに保存された他の Scene は保存時の定義を保持します。

Marker.cuemat の Tint で 2 体の色をまとめて変更できます。Saturate を通した色を Base Color へ接続しています。

マーカーは Samples/Locomotion と同じ 4 種類の姿勢を使い、見た目の位置から合成比を比較できます。実際の移動やカメラの追従は行いません。
