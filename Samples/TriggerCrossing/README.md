# TriggerCrossing

CueRuntime 対応の M26 開発 SDK 用。内蔵 Cube と自作スクリプトだけを使用します。

1. プロジェクトを開き、Build Scripts から Play を開始します。
2. Player が 1 Tick で移動し、右側の目印 Target と同じ高さに止まります。
3. First と Last の進入・退出が各 1 回、合計 4 回なら高さ 4 になります。Filtered はレイヤーが異なり、Disabled は非アクティブ、Discrete は連続検出が無効です。
4. First の Collider の通過検出をオフにして保存し、再生し直すと高さは 2 になります。元に戻してから製品ビルドします。

CueEngine の MIT ライセンスを適用します。
