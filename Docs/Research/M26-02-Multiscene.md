# M26 追加 Scene と実行中の環境

対象は #289 と #290。編集用の Scene、再生中の World、描画へ渡す値にはそれぞれ異なる寿命がある。

## 実体を選ぶ

1. 同一 Scene を 2 回追加ロードする。Hierarchy に表示される名前が同じでも、末尾の `#番号` が異なる。起動 Scene は `#0`。
2. Play または Debug Play で、片方のグループの Object を選択する。Scene View の描画物からも同じ対象を選択できる。Inspector で Transform と公開した Script の数値を変更する。
3. もう一方を選択して初期値を確認する。変更した実体をアンロードし、同じ Scene を再度読み込む。新しい番号になり、元の選択が外れる。
4. 停止すると編集側の選択へ戻る。再生中の変更は保存対象、Undo、Redo に入らない。

通信のキーは起動 Scene では永続 Object UUID、追加 Scene では `要求番号:永続Object UUID`。Script の変更にはさらに Script の Instance UUID を使う。要求番号は同じ Play Session では再利用しない。親子関係、選択、描画物 ID、Transform と Script 操作の応答にも同じキーを使う。破棄を予約した追加 Scene や解放済みの要求は子で拒否する。次の Play は別 Session となる。

Inspector の Object 参照は同じ Scene 実体に限定する。検索とドラッグ＆ドロップの両方で別実体を候補から外し、Property には Scene 内の永続 UUID だけを渡す。

初回の View 応答で公開済みの追加 Scene の不変定義を送る。次回から同じ要求番号は本文を省略し、親が保持する直前の定義を使う。チケットが消えたら親の一覧からも除く。製品では Inspector 用の複製を作らない。個別生成した動的 Prefab と単体 Entity はこの Scene 一覧の対象外。大規模な追加 Scene では初回応答も既存の IPC サイズ制限を受ける。

## 環境の選択順

| World の状態 | 使用する空、環境光、IBL |
| --- | --- |
| 起動 Scene が生存 | 起動 Scene の設定を維持する。追加しても変更しない |
| 起動 Scene を破棄 | 公開済みの追加 Scene を要求番号の昇順で調べ、最初の Scene を環境の所有元とする。Prefab は除外する |
| 所有元を破棄 | 残りの Scene から同じ規則で再選択する。空だけを別の Scene から補完しない |
| 所有元または設定がない | 空と IBL を無効にし、背景色と環境光には Renderer 既定値を使う |

Hierarchy の先頭グループに「環境」と表示する。この選択と主カメラは独立している。追加ロードや環境切り替え時の自動カメラ設定は行わない。主カメラ未指定と、要求した IBL の生成に失敗した場合は Hierarchy の警告とログを確認する。

Scene の依存に Cubemap を含め、読み込み成功までは公開しない。追加 Scene は所有する設定と Cubemap を同じ更新境界で公開・解放する。Play では制作データからプレビューを計算し、Windows 製品 App は Pack 内の Cook 済みの SH 係数と鏡面用 Mip を参照する。設定なしへ切り替えると前の IBL は使用しない。

## 回帰試験

- `Cue.GameRuntime.SceneStreaming` は製品と共通の GameSession に対し Pack と同じ依存検証を通し、起動中の環境光 0.25、破棄後 0.75、すべて破棄した後の設定なしを確認する。異なる実体への変更、再読込後の旧要求拒否、主カメラの維持と破棄、動的 Prefab の通知も検査する。
- `Cue.Script.Multiscene` は実際の CuePlayHost を Play と Debug Play の 2 回起動する。Debug では試験自身の子プロセスだけに DebugConnection を接続する。起動元と追加した 2 実体の Object UUID と Script UUID はすべて同じ。片方の Transform と公開値を変更し、再読込後の旧操作に拒否応答が戻ること、起動 Scene を破棄すると追加 Scene の空と IBL 設定・環境光を受け取ること、停止後の起動本文が同一であることを検査する。
- `Engine/Tests/Script/Multiscene/Night.dds` は `CuePrefabTests.exe --cubemap` が生成する 2×2、6 面の黒い HDR 試験画像。判定対象は参照先と設定値で、表示色の目視検査には向かない。

Editor 画面と Windows 製品 App の最終比較では、異なる明るさと色の空を設定した 2 Scene と、どちらにも属さない常設カメラを使う。追加前、追加直後、起動 Scene 破棄後、追加 Scene 破棄後を同一画角で比較する。個々の自動試験はこの実画面比較や Visual Studio の接続操作を代替しない。

## 検証結果

2026-12-27 の Windows x64 Debug で `Cue.Runtime.World` と `Cue.GameRuntime.SceneStreaming` が成功。`Cue.Script.Multiscene` 相当の直接起動を修正後に 4 回連続で実施し、Play 4 回、Debug Play 4 回で成功した。別プロセスの確認対象は View 応答に含む値まで。Editor の手動操作と Windows 製品 App の実画面比較は未実施。

## SDK 統合時の追加検証

[SceneLifecycle](../../Engine/Tests/Script/SceneLifecycle) を使い、Play とテスト用デバッガーでの Debug Play の環境応答に加え、Windows 製品 App で起動時の空、起動 Scene 破棄後の追加 Scene の夜空、全 Scene 破棄後の背景色を確認した。テストの実行方法は [M26 の検証記録](M26-Completion.md) を参照。
