# 指摘ごとの根拠と確認手順

[調査概要](README.md) ｜ [絞り込み用の一覧](findings.csv) ｜ [固定値の扱い](settings.md)

「再現」は記載した範囲だけを実行した結果です。「コード」は分岐と返却値を確認、「条件」は操作や用途に依存するリスク、「計測候補」は性能差を要測定、「設計」「候補」は整理を提案する項目です。高・中・低は調査後に手を付ける優先度です。下記の確認手順は改善後の受入案で、今回の実行結果は[試験記録](verification.md)に記載しています。

## CueEditor・保存と制作操作（8件）

<a id="e01"></a>

### E01　Effect単独の編集が終了確認から漏れる

**高優先度**　条件 ／ 保存

別Effectを開くときの確認はあるが、終了・他Projectへ移る判定はSceneとInput中心。未保存の.cuefxだけがある場合に破棄、製品ビルドでは旧版を使う恐れ。

- **対応案**　保存対象を一覧化し、閉じる・開く・ビルドで同じ確認を通す。
- **確認手順**　Effectのみ変更し、終了・Project変更・Buildごとに保存／破棄／取消を確認。
- **根拠**　[EffectEditor.cpp L545](../../../Engine/Source/EditorUi/Private/EffectEditor.cpp#L545) ・ [EditorHost.cpp L2751](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2751) ・ [EditorUi.cpp L455](../../../Engine/Source/EditorUi/Private/EditorUi.cpp#L455)

<a id="e02"></a>

### E02　別ブランチにEffectの下書きが残る

**高優先度**　条件 ／ 保存

Git切替後に同じProjectパス・IDのEffectを再度開くと、ウィンドウを隠しただけの旧ドラフトを新しいファイルへ保存し得る。

- **対応案**　ブランチ切替は従来方針どおり未保存内容を破棄。編集世代・履歴・遅れて届く結果も失効させる。
- **確認手順**　同一IDで色が違うA・Bを用意。Aの編集中にBへ変更し、再表示と保存後もBの色を確認。
- **根拠**　[EditorHost.cpp L1346](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L1346) ・ [EditorHost.cpp L1894](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L1894) ・ [EditorUi.cpp L617](../../../Engine/Source/EditorUi/Private/EditorUi.cpp#L617) ・ [EffectEditor.cpp L579](../../../Engine/Source/EditorUi/Private/EffectEditor.cpp#L579) ・ [EffectEditor.cpp L596](../../../Engine/Source/EditorUi/Private/EffectEditor.cpp#L596) ・ [AssetCatalog.cpp L2170](../../../Engine/Source/Assets/Private/AssetCatalog.cpp#L2170)

<a id="e03"></a>

### E03　同一ブランチ内でScene・Prefabを上書きできる

**高優先度**　条件 ／ 保存

Git HEAD監視で同一HEADの外部保存は拾えない。ファイル置換は破損を防いでも、別Editorが先に保存した内容の保護にはならない。

- **対応案**　読込時の版と保存対象を照合。競合時は再読込・別名保存を提示し、照合から置換までの競合も扱う。
- **確認手順**　2セッションから同じファイルを開き、後発の保存で先行変更が残ること。
- **根拠**　[EditorGitHead.cpp L96](../../../Engine/Source/EditorHost/Private/EditorGitHead.cpp#L96) ・ [EditorHost.cpp L1422](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L1422) ・ [EditorHost.cpp L2631](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2631) ・ [EditorApplication.cpp L649](../../../Engine/Source/Editor/Private/EditorApplication.cpp#L649) ・ [EditorApplication.cpp L675](../../../Engine/Source/Editor/Private/EditorApplication.cpp#L675)

<a id="e04"></a>

### E04　未知のApp設定を既定値で置き換え得る

**高優先度**　条件 ／ 保存

形式1～7以外の読込エラー後に既定値で編集可能な経路がある。例えば版8でタイトルを変えると未対応項目を失う恐れ。再読込してから更新する別経路もある。

- **対応案**　ファイルなし、読込不能、未対応版を区別し、後二者は保存を止める。明示した初期化だけバックアップ後に許可。
- **確認手順**　版8・壊れた設定・初回作成でタイトル変更。前二者のファイル内容が不変か比較。
- **根拠**　[GameAppSettings.cpp L132](../../../Engine/Source/ProjectBuild/Private/GameAppSettings.cpp#L132) ・ [EditorHost.cpp L2977](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2977) ・ [EditorHost.cpp L1954](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L1954) ・ [BuildPanel.cpp L196](../../../Engine/Source/EditorUi/Private/BuildPanel.cpp#L196) ・ [EditorHost.cpp L4251](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L4251) ・ [GameAppSettings.cpp L211](../../../Engine/Source/ProjectBuild/Private/GameAppSettings.cpp#L211) ・ [GameAppSettings.cpp L273](../../../Engine/Source/ProjectBuild/Private/GameAppSettings.cpp#L273) ・ [EditorHost.cpp L5204](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L5204)

<a id="e05"></a>

### E05　アニメーション速度の連続編集で履歴を消費

**中優先度**　コード ／ 操作

ドラッグ中の変更ごとにScene再構築とUndo登録が走る経路がある。履歴上限128件。長いドラッグで古い操作が消え得る。

- **対応案**　Transform同様に操作開始から確定を1件に集約し、プレビューと履歴登録を分ける。
- **確認手順**　200回の値変化後、Undo 1回で操作開始前に戻り、以前の履歴も残ること。
- **根拠**　[TransformInspectorPanel.cpp L507](../../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L507) ・ [EditorHost.cpp L4078](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L4078) ・ [EditorApplication.cpp L1767](../../../Engine/Source/Editor/Private/EditorApplication.cpp#L1767) ・ [EditorApplication.cpp L1127](../../../Engine/Source/Editor/Private/EditorApplication.cpp#L1127) ・ [EditorApplication.cpp L415](../../../Engine/Source/Editor/Private/EditorApplication.cpp#L415) ・ [SceneDocument.h L38](../../../Engine/Source/Editor/Public/Editor/SceneDocument.h#L38)

<a id="e06"></a>

### E06　自動復旧の対象と空白期間

**中優先度**　コード ／ 復旧

約3秒間隔の復旧記録にPrefabが入らず、未処理の復旧記録があると次の編集も記録されない。

- **対応案**　文書別の復旧記録にし、対象と停止理由を明示。復旧記録の保管数だけを制限する。
- **確認手順**　未処理の復旧記録を残し別文書・Prefabを変更。再起動後に各世代が選べること。
- **根拠**　[EditorHost.cpp L2688](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2688) ・ [SceneMenuBar.cpp L453](../../../Engine/Source/EditorUi/Private/SceneMenuBar.cpp#L453)

<a id="e07"></a>

### E07　Game Viewと製品Appで描画条件が揃わない

**中優先度**　コード ／ 設定

表示・ポスト設定には反映経路があるが、Editor内の照明経路やLODの選択と製品用設定は別管理。異方性フィルタとHalf Lambertも製品用構造体に同じ項目がない。

- **対応案**　作業用設定を維持しつつ「製品設定でプレビュー」と差分表示を追加。製品にも必要な項目を版付きで保存。
- **確認手順**　同じカメラで製品設定とGame Viewの実効値を比較し、作業用設定に戻せること。
- **根拠**　[EditorHost.cpp L615](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L615) ・ [EditorHost.cpp L2132](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2132) ・ [EditorHost.cpp L4882](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L4882) ・ [BuildPanel.cpp L168](../../../Engine/Source/EditorUi/Private/BuildPanel.cpp#L168) ・ [EditorHost.cpp L4251](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L4251) ・ [WindowsGame.cpp L606](../../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L606) ・ [GameAppSettings.h L23](../../../Engine/Source/ProjectBuild/Public/ProjectBuild/GameAppSettings.h#L23) ・ [SceneRenderer.h L222](../../../Engine/Source/Renderer/SceneRender/Public/SceneRender/SceneRenderer.h#L222) ・ [SceneRenderer.h L262](../../../Engine/Source/Renderer/SceneRender/Public/SceneRender/SceneRenderer.h#L262)

<a id="e08"></a>

### E08　Scene ViewのWireframeがGame Viewにも波及

**中優先度**　コード ／ 分離

両View共通の状態にWireframeを含めるため、片側の確認操作でMesh Shader・Ray系・VRSの適用条件まで変わる。

- **対応案**　デバイス能力とViewごとの解決結果を別にし、共有しなければならない制約だけ明記。
- **確認手順**　Game Viewで各機能を単独有効化。SceneだけWireframeにしてGameの実効経路を比較。
- **根拠**　[EditorHost.cpp L2161](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2161) ・ [EditorHost.cpp L4754](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L4754) ・ [SceneHardware.h L92](../../../Engine/Source/Renderer/SceneRender/Public/SceneRender/SceneHardware.h#L92) ・ [SceneHardware.h L121](../../../Engine/Source/Renderer/SceneRender/Public/SceneRender/SceneHardware.h#L121) ・ [DX12SceneRenderer.cpp L7344](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L7344) ・ [DX12SceneRenderer.cpp L7709](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L7709)

## ゲーム実行・Script・Scene・物理（13件）

<a id="g01"></a>

### G01　Play中のScript入力拒否がセッション失敗に昇格

**高優先度**　コード ／ 継続性

既存Objectに対する古いInstance ID・未生成のScript・値検証失敗もSetter実行前に返る。GameSessionが一律に失敗を保持しPlayHostが応答後に終了。Editor側検証を通過した場合が対象。

- **対応案**　変更前の入力拒否と実行後に状態が不定となる失敗を分類。前者は拒否理由だけ返す。
- **確認手順**　無効なInstance ID、範囲外の値、正しい値の順に送り、同じセッションで最後の値が通ること。
- **根拠**　[ScriptSystem.cpp L2403](../../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L2403) ・ [ScriptData.cpp L227](../../../Engine/Source/ScriptData/Private/ScriptData.cpp#L227) ・ [GameSession.cpp L328](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L328) ・ [GameSession.cpp L392](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L392) ・ [Main.cpp L455](../../../Engine/Source/PlayHost/Main.cpp#L455)

<a id="g02"></a>

### G02　Scene UIとScript UIの合計超過でゲームが失敗

**高優先度**　コード ／ 上限

同一フレームに40件ずつなら単独では許容されるが、合算80件で64件を超える。GameSession.game_ui.capacityが継続状態に残る。

- **対応案**　Scene編集時の検証に動的UIの予約分を含める。実行時は追加側に理由を返し既存UIを維持。
- **確認手順**　合計63・64・65件と40＋40件。超過直後も更新・描画・既存ボタン入力が継続すること。
- **根拠**　[GameUi.h L10](../../../Engine/Source/RenderData/Public/RenderData/GameUi.h#L10) ・ [GameSession.cpp L301](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L301) ・ [GameSession.cpp L305](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L305)

<a id="g03"></a>

### G03　画面設定確認が既存Widgetを押し出す

**中優先度**　コード ／ 入力

製品AppでUIが上限の場合、設定確認表示のため既存末尾を外す。元の操作判定と実際に映るUIに差が生じ得る。

- **対応案**　システム用表示枠を別にし、確認中のゲーム入力ポリシーを明示。
- **確認手順**　64件目をボタンにして解像度変更・取消を行い、見えないボタンが押されず復帰すること。
- **根拠**　[WindowsGame.cpp L588](../../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L588) ・ [GameUi.h L10](../../../Engine/Source/RenderData/Public/RenderData/GameUi.h#L10)

<a id="g04"></a>

### G04　UIの前後関係でヒットテストが変わる

**中優先度**　コード ／ 入力

Scene側の操作対象を絞る判定と、Script側のText・Barを含めた矩形判定が混在。手前のラベルが背面ボタンを遮る場合がある。

- **対応案**　重なり順・有効状態・入力透過を含む共通判定を1か所にまとめる。
- **確認手順**　SceneとScriptの出所を交換し、透過ラベルと遮断パネルの両方で結果が同じか確認。
- **根拠**　[GameUiLayout.cpp L140](../../../Engine/Source/SceneRuntime/Private/GameUiLayout.cpp#L140) ・ [GameSession.cpp L193](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L193) ・ [ScriptSystem.cpp L184](../../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L184)

<a id="g05"></a>

### G05　追加Sceneへ環境と音声の所有権が移らない

**高優先度**　条件 ／ 寿命

環境光と開始音声は起動時に取得し、製品の空も起動Scene由来。追加読込・解放で自動的に次の環境へ切り替える経路が見当たらない。加算ロードでは起動側を維持する仕様もあり得る。

- **対応案**　環境を担当するSceneを明示選択。音源をScene Instanceごとに開始・停止し、解放時の規約を決める。
- **確認手順**　別の空・環境光・開始音を持つAとBで、追加、担当変更、解放、再読込を試す。
- **根拠**　[GameSession.cpp L123](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L123) ・ [GameSession.cpp L298](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L298) ・ [WindowsGame.cpp L138](../../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L138) ・ [WindowsGame.cpp L614](../../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L614) ・ [SceneStreaming.cpp L44](../../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L44) ・ [SceneStreaming.cpp L622](../../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L622)

<a id="g06"></a>

### G06　Play操作が起動Sceneの検索に固定

**中優先度**　コード ／ 対象

追加SceneにあるObjectへのInspector変更で起動InstanceからIDを探す。別Instanceに同じIDがある場合も区別できない。

- **対応案**　Play通信に世代付きInstance識別子を添え、解放済みの変更は拒否。
- **確認手順**　同じSceneを2回ロード。2個目だけ変更し、解放後の古い要求が1個目に届かないこと。
- **根拠**　[Main.cpp L179](../../../Engine/Source/PlayHost/Main.cpp#L179) ・ [GameSession.cpp L328](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L328) ・ [GameSession.cpp L367](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L367) ・ [GameSession.cpp L381](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L381)

<a id="g07"></a>

### G07　Prefabの最後のObject破棄と要求枠返却が別

**中優先度**　条件 ／ 寿命

SceneとPrefabは要求256枠を共用。Object単体を破棄してもInstanceのUnloadと同じ扱いにはならない。明示解放を省く使い方で空のInstanceが枠を占め続ける恐れ。

- **対応案**　明示Unloadの必要性をAPIで明確にする。自動返却は空Instanceの利用契約を決めてから導入。
- **確認手順**　1 Objectの生成→破棄を257回。明示Unloadあり／なしで生存Instanceと要求枠を比較。
- **根拠**　[SceneStreaming.cpp L19](../../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L19) ・ [SceneStreaming.cpp L103](../../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L103) ・ [SceneStreaming.cpp L118](../../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L118) ・ [SceneStreaming.cpp L633](../../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L633) ・ [AsyncRequests.cpp L275](../../../Engine/Source/Script/Private/AsyncRequests.cpp#L275) ・ [World.cpp L498](../../../Engine/Source/Runtime/Private/World.cpp#L498)

<a id="g08"></a>

### G08　Effect・UIが追加読込の先読みから漏れる

**中優先度**　計測候補 ／ 読込

追加Sceneの依存抽出がModel・Material中心。Effectの初回解決やUI用Texture取得がSnapshot作成・描画準備まで遅れる。起動時と同じ資産を別経路から再照会する。実ディスクの再読込頻度は未測定。

- **対応案**　起動と追加の依存列挙・先読み・公開・解放を共通化し、未完了時の代替表示を明示。
- **確認手順**　同じEffectを複数Sceneで共有し、初回フレームの同期I/O件数、待ち時間、解放後の参照数を測る。
- **根拠**　[SceneStreaming.cpp L44](../../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L44) ・ [ProductSceneAssets.cpp L197](../../../Engine/Source/WindowsHost/Private/ProductSceneAssets.cpp#L197) ・ [GameSession.cpp L263](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L263) ・ [ResourceManager.cpp L417](../../../Engine/Source/Assets/Private/ResourceManager.cpp#L417) ・ [RuntimeSceneTextures.cpp L190](../../../Engine/Source/GameHost/Windows/Private/RuntimeSceneTextures.cpp#L190)

<a id="g09"></a>

### G09　Scriptの照合が毎Tickの走査に依存

**中優先度**　計測候補 ／ 重複

有効Entity列挙後、登録と実体を両方向で線形検索する経路がある。Script数Sの多い場合に照合が最大でS²に比例し得る。

- **対応案**　実行順配列と世代付き索引を分け、追加・無効化・順序変更の時だけ再構築する。
- **確認手順**　100／1,000／10,000本で定常時と追加削除時を別計測し、購読解除と実行順も照合。
- **根拠**　[ScriptSystem.cpp L1874](../../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1874) ・ [ScriptSystem.cpp L1911](../../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1911) ・ [ScriptSystem.cpp L1947](../../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1947) ・ [ScriptSystem.cpp L2245](../../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L2245) ・ [ScriptSystem.cpp L2255](../../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L2255)

<a id="g10"></a>

### G10　不正なクリップ番号が先頭に置換される

**中優先度**　コード ／ アニメーション

スクリプト設定から描画までの間で上限外の番号が先頭クリップに補正され、再取込でクリップ構成が変わっても意図しない再生を見逃し得る。

- **対応案**　解決時にID・名前との照合と一度だけの診断を行い、実際に使用した番号も返す。
- **確認手順**　クリップ数0・1・複数で範囲外を指定。再取込で順序も変え、参照と警告を確認。
- **根拠**　[ScriptSystem.cpp L1611](../../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1611) ・ [MeshRendererComponent.h L116](../../../Engine/Source/Runtime/Public/Runtime/Components/MeshRendererComponent.h#L116) ・ [DX12SceneRenderer.cpp L3118](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L3118)

<a id="g11"></a>

### G11　手動動作と移動速度による自動選択の優先度

**中優先度**　条件 ／ アニメーション

同じ速度域のまま単発動作を終了した場合と、途中で速度域をまたいだ場合で、自動復帰や割り込みの扱いが揃わない可能性。

- **対応案**　手動再生中の割り込み可否と完了後の復帰先を指定する。
- **確認手順**　歩行中の攻撃から歩行継続、走行移行、停止を試し、ブレンドと終了時刻を比べる。
- **根拠**　[MeshRendererComponent.h L179](../../../Engine/Source/Runtime/Public/Runtime/Components/MeshRendererComponent.h#L179) ・ [MeshRendererComponent.h L116](../../../Engine/Source/Runtime/Public/Runtime/Components/MeshRendererComponent.h#L116) ・ [ScriptSystem.cpp L1611](../../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L1611)

<a id="g12"></a>

### G12　物理の並列数と上限がエンジンの設定から独立

**中優先度**　コード ／ 設定

JoltはCPUスレッド数を独自に参照し最大2ワーカー。Body 16,384・Pair 65,536・Contact 16,384。更新1ステップ、滑り判定最大3回。初期化や更新の失敗はゲーム継続に影響。

- **対応案**　物理専用プールは維持可能。総スレッド予算・縮退時の実効数を共通管理し、接触超過は診断とシーン検証に出す。
- **確認手順**　ワーカー0・1・2、混雑時の接触数超過を検証。物理失敗時に衝突を黙って無効にしない。
- **根拠**　[PhysicsSystem.cpp L68](../../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L68) ・ [PhysicsSystem.cpp L793](../../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L793) ・ [PhysicsSystem.cpp L927](../../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L927) ・ [PhysicsSystem.cpp L1419](../../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L1419) ・ [GameSession.cpp L220](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L220)

<a id="g13"></a>

### G13　製品・Playの更新条件が独立に固定

**中優先度**　コード ／ 設定

製品は描画上限を指定できる一方、シミュレーション60 Hz・1枠・専用ワーカーなしで初期化。Playにも16,666,667 nsの時間刻みが複数箇所にある。表示上限と物理刻みを一括変更すると挙動を変え得る。

- **対応案**　固定更新、描画上限、バッファリング、専用スレッドを別項目として定義。既定値の出所を揃える。
- **確認手順**　30／60／120の描画上限でも固定更新の経過時間と入力・物理の結果が揃うこと。
- **根拠**　[WindowsGame.cpp L289](../../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L289) ・ [WindowsGame.cpp L295](../../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L295) ・ [Main.cpp L483](../../../Engine/Source/PlayHost/Main.cpp#L483) ・ [Main.cpp L489](../../../Engine/Source/PlayHost/Main.cpp#L489) ・ [Main.cpp L589](../../../Engine/Source/PlayHost/Main.cpp#L589) ・ [Main.cpp L595](../../../Engine/Source/PlayHost/Main.cpp#L595)

## 描画・GPU・検証（10件）

<a id="r01"></a>

### R01　個別に正しいEffectを並べるだけで描画要求を拒否

**高優先度**　コード ／ 上限

1発生器4,096粒子のEffectを5個同時に出すと20,480。合計16,384粒子または128発生器を超えると、超過分だけでなくSceneRenderer.effect_emittersの失敗になる。Play通信側にも制限。

- **対応案**　Scene合計の見積りと実行時の優先順位を設け、予算超過分だけを抑える。Previewと本編の予算を明記。
- **確認手順**　4個・5個および128・129発生器で他の描画・Playが続き、超過数が分かること。
- **根拠**　[EffectAsset.h L24](../../../Engine/Source/Assets/Public/Assets/EffectAsset.h#L24) ・ [RenderSceneExtraction.cpp L248](../../../Engine/Source/SceneRuntime/Private/RenderSceneExtraction.cpp#L248) ・ [PlayTransport.cpp L50](../../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L50) ・ [PlayTransport.cpp L805](../../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L805) ・ [DX12SceneRenderer.cpp L2611](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L2611) ・ [DX12SceneRenderer.cpp L12241](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L12241) ・ [EditorHost.cpp L2586](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2586)

<a id="r02"></a>

### R02　スキン変形と影が経路で欠落

**高優先度**　コード ／ 互換

変形処理はClassicかつ非Deferredでのみ実行。対象のShadow Passは変形前の影を誤描画しないためスキン付きモデルを明示的に除外する。

- **対応案**　経路選択時に対象モデルへの影響を警告。変形済み頂点を本描画と影で共有するか、対応経路に限定。
- **確認手順**　BrainStemでClassic Forward、Deferred、Modernの同一時刻を比較。姿勢・影・警告を確認。
- **根拠**　[DX12SceneRenderer.cpp L135](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L135) ・ [DX12SceneRenderer.cpp L3660](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L3660) ・ [DX12SceneRenderer.cpp L4412](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L4412) ・ [DX12SceneRenderer.cpp L5446](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L5446)

<a id="r03"></a>

### R03　IBLの有効条件がスキン描画の判定に依存

**中優先度**　コード ／ 互換

拡散・鏡面IBLはClassicのVertex Shaderかつ非Deferredでのみ有効。判定がdraws_skinned_meshesに結びつき、スキン対応を拡大するとIBLの可否も変わり得る。

- **対応案**　ハード対応とは別に機能の組合せ表を持つ。経路ごとに理由を表示し、スキンとIBLの述語を分ける。
- **確認手順**　同一HDRと球で各経路を切替。IBLの要求値・実効値・表示を照合。
- **根拠**　[DX12SceneRenderer.cpp L135](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L135) ・ [DX12SceneRenderer.cpp L141](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L141) ・ [DX12SceneRenderer.cpp L148](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L148) ・ [DX12SceneRenderer.cpp L3577](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L3577) ・ [DX12SceneRenderer.cpp L3621](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L3621) ・ [SceneHardware.h L71](../../../Engine/Source/Renderer/SceneRender/Public/SceneRender/SceneHardware.h#L71)

<a id="r04"></a>

### R04　スキン・半透明がシーン全体の常駐再利用を止める

**中優先度**　計測候補 ／ 更新

Classic Forwardでスキン、または半透明Materialを含むと共通のcanUseGpuTransformsが無効。静的な不透明群もresidentDrawsの再利用対象から外れる。

- **対応案**　静的・動的・透過の変更世代を分け、常駐可能な群の更新だけ抑える。
- **確認手順**　同一視点で静的のみ、スキン1体追加、半透明1枚追加の候補準備時間・転送量・画像を比較。
- **根拠**　[DX12SceneRenderer.cpp L3660](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L3660) ・ [DX12SceneRenderer.cpp L3670](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L3670) ・ [DX12SceneRenderer.cpp L3716](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L3716) ・ [DX12SceneRenderer.cpp L12291](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L12291)

<a id="r05"></a>

### R05　影なしでもAtlasを計画

**中優先度**　計測候補 ／ 固定予算

Shadow Passは常時追加され、D32の4,096×2,560を要求。画素分は約40 MiB。Transientの共有や配置を含む実VRAM増分ではない。Cascade 4、Spot・Pointの枠にも上限。

- **対応案**　影なしの代替参照を用意し、必要時だけ確保。品質と総予算から枠を決める。
- **確認手順**　影0・1・多数のグラフと実常駐量を確認。ON／OFFを繰り返しても旧資源を早期解放しないこと。
- **根拠**　[DX12SceneRenderer.cpp L323](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L323) ・ [DX12SceneRenderer.cpp L5044](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L5044) ・ [DX12SceneRenderer.cpp L12428](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L12428)

<a id="r06"></a>

### R06　Hi-Zと描画候補の上限が同じ実装内に混在

**中優先度**　コード ／ 固定予算

遮蔽源48、196,608三角形、最小投影半径0.045は品質予算。一方524,280区画相当は1次元Dispatchから導かれ、複数Viewで別LODなら枠を2倍見積もる。

- **対応案**　品質値をプロファイルへ移し、Dispatch制限は処理分割と安全な件数検証で扱う。
- **確認手順**　上限直前・超過、2 View別LOD、遮蔽なしで欠落や件数の桁あふれを確認。
- **根拠**　[DX12SceneRenderer.cpp L74](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L74) ・ [DX12SceneRenderer.cpp L908](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L908) ・ [DX12SceneRenderer.cpp L12336](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L12336)

<a id="r07"></a>

### R07　一時転送と再利用の予算が別管理

**中優先度**　コード ／ 固定予算

転送の上限は384 MiBとTexture予算の2倍の大きい方。可変バッファの再利用には別の初期値16 MiB。予約上限であり、常時この容量を消費する意味ではない。

- **対応案**　常駐・転送中・返却待ち・再利用の実測と設定を並べ、低メモリ構成を用意。
- **確認手順**　読込取消・再要求・Unloadで各区分のピークと回収後を確認。
- **根拠**　[DX12SceneRenderer.cpp L84](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L84) ・ [DX12FrameGraphResources.h L95](../../../Engine/Source/Renderer/DX12/Public/DX12/DX12FrameGraphResources.h#L95)

<a id="r08"></a>

### R08　霧・空の解像度をC++とHLSLで別々に定義

**中優先度**　コード ／ 重複

霧64×36×32、空6面×64²、近接ライト数などを個別に固定。片側だけの変更で確保とサンプリング範囲がずれる。

- **対応案**　共通定義から生成する値と、品質で変える実際の解像度を分離。
- **確認手順**　奇数解像度を含む2段階の品質で、確保サイズ・Dispatch・参照座標を検証。
- **根拠**　[DX12SceneWeather.cpp L22](../../../Engine/Source/Renderer/DX12/Private/DX12SceneWeather.cpp#L22) ・ [DX12SceneWeather.cpp L83](../../../Engine/Source/Renderer/DX12/Private/DX12SceneWeather.cpp#L83) ・ [SceneWeather.hlsl L16](../../../Engine/Shader/Hlsl/SceneWeather.hlsl#L16) ・ [SceneWeather.hlsl L279](../../../Engine/Shader/Hlsl/SceneWeather.hlsl#L279)

<a id="r09"></a>

### R09　GPU完了待ちの停止診断が非対称

**中優先度**　条件 ／ 同期

CommandPoolのイベント待ちは無期限な経路があり、QueuePoolの期限付き待機と扱いが違う。前後のDevice Lost検査だけでは進行が止まった位置を報告しにくい。

- **対応案**　待機中の進捗・対象Fence・Device状態を共通診断へ。時間超過だけを完了とせず、GPU使用中の資源は保持。
- **確認手順**　遅延、正常完了、Device Lostを模擬し、未完了のAllocator・Uploadが再利用されないこと。
- **根拠**　[DX12FrameGraphFrames.cpp L592](../../../Engine/Source/Renderer/DX12/Private/DX12FrameGraphFrames.cpp#L592) ・ [DX12CommandPool.cpp L117](../../../Engine/Source/Renderer/DX12/Private/DX12CommandPool.cpp#L117) ・ [DX12QueuePool.cpp L406](../../../Engine/Source/Renderer/DX12/Private/DX12QueuePool.cpp#L406)

<a id="r10"></a>

### R10　DX12総合試験が時間切れになり、失敗箇所を特定できない

**高優先度**　再現 ／ 検証

既存DebugのSceneRendererは240.09秒で時間切れ。WARPで転送停止・再開、Resize、4,096 Material、5,000 Point Light等が同一テストに入り、失敗時の進行地点がログに出ない。製品の停止を示す証拠ではない。

- **対応案**　段階別に時間と最後の完了点を記録し、処理単位に試験を分割。WARPの初期化とFence待機を分けて原因を絞る。
- **確認手順**　同一バイナリの個別試験とハードウェア指定を比較し、時間切れ時にも停止段階が残ること。
- **根拠**　[CMakeLists.txt L219](../../../Engine/Tests/CMakeLists.txt#L219) ・ [DX12SceneRendererTests.cpp L2936](../../../Engine/Tests/Renderer/DX12SceneRendererTests.cpp#L2936) ・ [DX12SceneRendererTests.cpp L3041](../../../Engine/Tests/Renderer/DX12SceneRendererTests.cpp#L3041) ・ [DX12SceneRendererTests.cpp L3837](../../../Engine/Tests/Renderer/DX12SceneRendererTests.cpp#L3837) ・ [DX12SceneRendererTests.cpp L4581](../../../Engine/Tests/Renderer/DX12SceneRendererTests.cpp#L4581) ・ [DX12SceneRendererTests.cpp L5065](../../../Engine/Tests/Renderer/DX12SceneRendererTests.cpp#L5065)

## アセット・音声・配布（3件）

<a id="a01"></a>

### A01　取り込めるWAVと再生できるWAVの上限が違う

**高優先度**　再現 ／ 契約差

カタログとPackの音声サイズ上限は1 GiB。WindowsのWAV全体デコードは16 MiBで拒否する。48 kHz・16 bit・ステレオ90秒はPCMだけで17,280,000 B。デコーダー単体で16,777,216 Bは成功、+4 Bと90秒はAudio.wave.sizeで拒否。実際のPack経由は未試験。

- **対応案**　全体デコードの上限をCook時に対象方式別に検証し、長尺にはストリーム形式を案内。1 GiBの一括確保は避ける。
- **確認手順**　16 MiB前後の有効なWAV、90秒のWAV、長尺Oggを取り込み・Pack・Play・製品で照合。
- **根拠**　[AssetCatalog.cpp L43](../../../Engine/Source/Assets/Private/AssetCatalog.cpp#L43) ・ [AssetCatalog.cpp L440](../../../Engine/Source/Assets/Private/AssetCatalog.cpp#L440) ・ [AssetPack.cpp L49](../../../Engine/Source/Assets/Private/AssetPack.cpp#L49) ・ [AssetPack.cpp L91](../../../Engine/Source/Assets/Private/AssetPack.cpp#L91) ・ [WindowsAudioSystem.cpp L612](../../../Engine/Source/Audio/Windows/Private/WindowsAudioSystem.cpp#L612) ・ [AudioDecode.cpp L15](../../../Engine/Source/Audio/Windows/Private/AudioDecode.cpp#L15) ・ [AudioDecode.cpp L91](../../../Engine/Source/Audio/Windows/Private/AudioDecode.cpp#L91)

<a id="a02"></a>

### A02　ストリーミングのCPU側予算を製品設定から変更しにくい

**中優先度**　コード ／ 設定

起動パーサーは保留256件、CPUキャッシュ64 MiBの上書きを受ける。GPU用256 MiBにはEditorと生成経路があり、CPU側2項目は同じ経路にない。

- **対応案**　上級設定として保留数・CPU・GPUの初期値を同じ契約から出力し、実効値と区分別使用量を確認可能にする。
- **確認手順**　既定、低メモリ、大規模の各プロファイルを保存・再ビルドし、生成値と起動時の値を照合。
- **根拠**　[GameStartup.h L36](../../../Engine/Source/GameRuntime/Public/GameRuntime/GameStartup.h#L36) ・ [GameStartup.cpp L203](../../../Engine/Source/GameRuntime/Private/GameStartup.cpp#L203) ・ [WindowsGame.cpp L160](../../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L160) ・ [CueGameProject.cmake L355](../../../cmake/CueGameProject.cmake#L355) ・ [CueGameProject.cmake L565](../../../cmake/CueGameProject.cmake#L565)

<a id="a03"></a>

### A03　モデル取込の予算が入口ごとに異なる

**中優先度**　条件 ／ 取込

単独OBJ取込には64 MiB・100万規模の制約が残り、Scene取込にはより大きい入力・分割の別予算がある。全形式一律の上限とは言えない。

- **対応案**　予算を入力形式と出力区画に分け、利用する入口・超過値・分割可否を診断に表示。
- **確認手順**　同一OBJを両入口に渡し、生成頂点・索引・ピークメモリ・エラー表示を記録。
- **根拠**　[ObjImporter.cpp L45](../../../Engine/Source/ModelImport/Private/ObjImporter.cpp#L45) ・ [SceneImporter.h L53](../../../Engine/Source/ModelImport/Public/ModelImport/SceneImporter.h#L53)

## モジュール境界・重複・保守（8件）

<a id="b01"></a>

### B01　RHIの公開APIがAssets側のMeshDataを要求

**中優先度**　設計 ／ 依存

MeshPool::uploadがMeshDataを参照し、低レベル利用者にもAssetsの依存が伝播する。現時点で循環は検出していない。

- **対応案**　必要なストリーム、索引、範囲に絞った読取専用の引数をRenderData等に置く。変換は上位で行う。
- **確認手順**　Assetsのカタログを含めずRHIヘッダだけでコンパイルし、転送内容も比較。
- **根拠**　[CMakeLists.txt L4](../../../Engine/Source/Renderer/RHI/CMakeLists.txt#L4) ・ [MeshPool.h L8](../../../Engine/Source/Renderer/RHI/Public/RHI/MeshPool.h#L8)

<a id="b02"></a>

### B02　RuntimeのComponentが資産管理の広いヘッダを公開

**中優先度**　設計 ／ 依存

MaterialComponentがAssetCatalog・ModelAssetを直接取り込み、MeshRendererComponentも資産・描画型に結合している。型の共用自体は目的に合う。

- **対応案**　識別子・値型を小さいCueEngine用ヘッダへ。カタログ照会とGPU変換は抽出または解決処理へ。
- **確認手順**　Componentだけを参照する翻訳単位で、カタログ実装やDX12型を要求しないこと。
- **根拠**　[MaterialComponent.h L11](../../../Engine/Source/Runtime/Public/Runtime/Components/MaterialComponent.h#L11) ・ [MeshRendererComponent.h L15](../../../Engine/Source/Runtime/Public/Runtime/Components/MeshRendererComponent.h#L15)

<a id="b03"></a>

### B03　共通の製品ビルド定義がWindows実装も所有

**中優先度**　設計 ／ 依存

WindowsBuildPlatform.cppを共通Targetに列挙し、GameBuild.cppは条件付きでWindows固有APIを利用。現行Windows対象では差し支えないが、他OS追加時に共通層変更が必要。

- **対応案**　ターゲットの記述とホストOSサービスを区別し、OS依存の操作をWindows実装へ寄せる。
- **確認手順**　Windows以外の設定読取テストとWindows実ビルド契約テストを分ける。
- **根拠**　[CMakeLists.txt L2](../../../Engine/Source/ProjectBuild/CMakeLists.txt#L2) ・ [WindowsBuildPlatform.cpp L7](../../../Engine/Source/ProjectBuild/Private/WindowsBuildPlatform.cpp#L7) ・ [GameBuild.cpp L13](../../../Engine/Source/ProjectBuild/Private/GameBuild.cpp#L13) ・ [GameBuild.cpp L143](../../../Engine/Source/ProjectBuild/Private/GameBuild.cpp#L143)

<a id="b04"></a>

### B04　PhysicsとScriptRuntimeがTracyに直接依存

**中優先度**　設計 ／ 計測

Profilerに加えて各モジュールが個別にクライアントをリンクしヘッダも参照。Debug／Developmentの条件付きであり、製品に必ず含まれるとは言えない。

- **対応案**　ビルド条件と計測マクロの入口をProfilerに集約。スコープ寿命・ソース位置と無効時の無処理を維持。
- **確認手順**　TracyX有無と3構成でリンク・計測対象・Releaseの依存を確認。
- **根拠**　[CMakeLists.txt L15](../../../Engine/Source/Physics/CMakeLists.txt#L15) ・ [PhysicsSystem.cpp L48](../../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L48) ・ [CMakeLists.txt L9](../../../Engine/Source/ScriptRuntime/CMakeLists.txt#L9) ・ [ScriptSystem.cpp L17](../../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L17) ・ [CMakeLists.txt L15](../../../Engine/Source/Profiler/CMakeLists.txt#L15) ・ [CueTracyX.cmake L4](../../../cmake/CueTracyX.cmake#L4)

<a id="b05"></a>

### B05　Build・IDE起動でWindows Handleの所有処理が重複

**中優先度**　コード ／ 重複

move、release、reset、有効性判定に共通部分がある。現状の二重解放を確認したわけではない。

- **対応案**　CloseHandleを使う所有型だけをWindows共通実装へ。プロセスの待機と取消方針は呼出元に残す。
- **確認手順**　無効値、自己move、途中失敗、取消でハンドルが一度だけ閉じること。
- **根拠**　[IdeProcess.h L38](../../../Engine/Source/EditorIde/Windows/Private/IdeProcess.h#L38) ・ [BuildProcess.h L40](../../../Engine/Source/ProjectBuild/Windows/Private/BuildProcess.h#L40)

<a id="b06"></a>

### B06　JSON文字列のエスケープが3系統

**低優先度**　コード ／ 重複

AssetCooker・ProjectTool・GameWorkspaceに同様のquoted関数がある。引用符と制御文字への対応を別々に保守している。

- **対応案**　ツール共通の文字列出力関数とテストに集約。Runtimeの依存を増やさない。
- **確認手順**　日本語、改行、引用符、バックスラッシュ、制御文字を同じ期待値で確認。
- **根拠**　[AssetCooker.cpp L26](../../../Engine/Source/Assets/Tools/AssetCooker.cpp#L26) ・ [Main.cpp L22](../../../Engine/Source/ProjectTool/Main.cpp#L22) ・ [GameWorkspace.cpp L44](../../../Engine/Source/ProjectBuild/Windows/Private/GameWorkspace.cpp#L44)

<a id="b07"></a>

### B07　製品設定の解釈がC++とCMakeに分散

**中優先度**　設計 ／ 重複

Editorでの検証・保存とパッケージ設定の生成が、それぞれフィールド順、版、初期値を扱う。片側だけの追加で結果がずれ得る。

- **対応案**　同一の版別テストデータを両方に流す。可能なら製品設定の読取元を一つにする。
- **確認手順**　旧版から最新版と未知の版で、受理可否・タイトル・GPU予算・照明の一致を調べる。
- **根拠**　[GameAppSettings.cpp L132](../../../Engine/Source/ProjectBuild/Private/GameAppSettings.cpp#L132) ・ [GameAppSettings.cpp L211](../../../Engine/Source/ProjectBuild/Private/GameAppSettings.cpp#L211) ・ [CueGameProject.cmake L351](../../../cmake/CueGameProject.cmake#L351) ・ [CueGameProject.cmake L406](../../../cmake/CueGameProject.cmake#L406)

<a id="b08"></a>

### B08　単文のif・elseなどで波括弧の省略が残る

**低優先度**　候補 ／ 保守

所有権や失敗状態更新を含む範囲にもある。候補抽出だけで誤動作とは判断できない。

- **対応案**　失敗時処理・寿命管理から優先。構文を見て確認し、自動整形のみの差分を機能修正と分ける。
- **確認手順**　変更ファイルのビルド、条件の真偽両方、静的検査による再発確認。
- **根拠**　[BuildProcess.h L40](../../../Engine/Source/ProjectBuild/Windows/Private/BuildProcess.h#L40) ・ [GameSession.cpp L325](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L325) ・ [Main.cpp L40](../../../Engine/Source/ProjectTool/Main.cpp#L40)

## TracyX・Viewer・計測連携（10件）

<a id="t01"></a>

### T01　比較後の欠測が100%改善に見える

**高優先度**　再現 ／ 誤集計

Presentを100件から0件にした実行でp95・p99とも−100%。欠測警告は別にあるが、表示側が数値を出せる状態。対照の16→12 msは−25%。

- **対応案**　比較率を有効な両標本と非ゼロの基準値がある場合だけ計算し、他は「比較不可」と件数を表示。
- **確認手順**　両方0、片方0、基準が0 ns、同値、25%短縮を全指標で試す。
- **根拠**　[TracyX/Comparison.cpp L49](../../../../TracyX/tracyx/src/Comparison.cpp#L49) ・ [TracyX/Comparison.cpp L65](../../../../TracyX/tracyx/src/Comparison.cpp#L65) ・ [TracyX/Comparison.cpp L111](../../../../TracyX/tracyx/src/Comparison.cpp#L111) ・ [TracyX/TracyXPanel.cpp L1010](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L1010)

<a id="t02"></a>

### T02　Agentを再起動するとLiveの新しい記録を取りこぼし得る

**高優先度**　条件 ／ 世代管理

同一ゲームを維持してAgentだけ再起動するとEvent IDは再び先頭から始まる。Viewerが前回の最大ID以下を捨てる可能性。プロセス切替でも旧整列インデックスの扱いに注意。

- **対応案**　Agentの起動世代をプロトコルに加え、プロセスと併せて受信履歴・整列結果・選択を一括初期化。
- **確認手順**　ゲーム継続でAgent再起動、新しいPIDへの切替、同世代の再接続で欠落・二重登録・旧選択を確認。
- **根拠**　[TracyX/Agent.cpp L66](../../../../TracyX/tracyx/agent/Agent.cpp#L66) ・ [TracyX/Agent.cpp L91](../../../../TracyX/tracyx/agent/Agent.cpp#L91) ・ [TracyX/Agent.cpp L114](../../../../TracyX/tracyx/agent/Agent.cpp#L114) ・ [TracyX/TracyXPanel.cpp L175](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L175) ・ [TracyX/TracyXPanel.cpp L203](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L203) ・ [TracyX/TracyXPanel.cpp L897](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L897) ・ [TracyX/TracyXPanel.cpp L1243](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L1243) ・ [TracyX/TracyXPanel.cpp L1282](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L1282)

<a id="t03"></a>

### T03　Live計測中のPIX添付先が未確定

**高優先度**　条件 ／ 保存

Liveでも読込済み状態になるが、セッションディレクトリは保存済み記録の読込で設定される。初回Liveで相対パス、保存済み記録から切替後は以前の保存先が残る恐れ。

- **対応案**　Liveと保存済みを区別し、保存先の確定前は添付不可。添付・索引・再読込で同一のパス変換を使う。
- **確認手順**　初回Live、保存A→Live B、日本語名の保存先で、B以外にファイルや索引を残さないこと。
- **根拠**　[TracyX/TracyXPanel.cpp L197](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L197) ・ [TracyX/TracyXPanel.cpp L239](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L239) ・ [TracyX/TracyXPanel.cpp L944](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L944) ・ [TracyX/TracyXPanel.cpp L1029](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L1029) ・ [TracyX/TracyXPanel.cpp L1042](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L1042) ・ [TracyX/TracyXPanel.cpp L1054](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L1054)

<a id="t04"></a>

### T04　Agentの履歴制限とViewerの保持量が連動しない

**中優先度**　計測候補 ／ 保持

Agentは古いイベントを落とすが、Viewerは追加を続け、変更時に約500 ms間隔で全履歴を再整列する経路がある。

- **対応案**　表示用リングと保存用記録を分離。差分追加・索引更新と失効した選択の処理を行う。
- **確認手順**　同じイベント量を長時間流し、常駐量、再整列時間、欠測数、選択維持を計測。
- **根拠**　[TracyX/Agent.cpp L115](../../../../TracyX/tracyx/agent/Agent.cpp#L115) ・ [TracyX/Agent.cpp L646](../../../../TracyX/tracyx/agent/Agent.cpp#L646) ・ [TracyX/TracyXPanel.cpp L203](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L203) ・ [TracyX/TracyXPanel.cpp L315](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L315) ・ [TracyX/TracyXPanel.cpp L374](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L374) ・ [TracyX/TracyXPanel.cpp L1114](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L1114)

<a id="t05"></a>

### T05　共通のRay準備をScene Viewに計上

**中優先度**　コード ／ 誤帰属

両Viewの前に置くScene.RayPrepareを、名前からViewへ分類する側でScene Viewに寄せる。片側のコスト比較が歪む。

- **対応案**　共通・Scene・Gameの区分を送信。文字列による推定は旧データのみにする。
- **確認手順**　Gameのみ、Sceneのみ、両方表示で、共有分が1回だけ計上されること。
- **根拠**　[DX12SceneRenderer.cpp L9478](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L9478) ・ [DX12SceneRenderer.cpp L12436](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L12436) ・ [DX12SceneRenderer.cpp L12544](../../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L12544) ・ [TracyX/CueFrameTrace.hpp L69](../../../../TracyX/tracyx/include/tracyx/CueFrameTrace.hpp#L69) ・ [TracyX/TracyXPanel.cpp L734](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L734)

<a id="t06"></a>

### T06　時計の残差未算出と0が区別できない

**中優先度**　条件 ／ 診断

Viewerの整列で更新した残差値と比較・診断が参照する記録側の値が異なる。記録値の既定0をそのまま使うと未確認を正常値と解釈し得る。

- **対応案**　算出済みフラグ、残差、受信欠落数を同じ集計に渡し、未算出を明記。
- **確認手順**　欠測、残差0、1 ms超、イベント脱落でLiveと保存後の警告を比較。
- **根拠**　[TracyX/Session.hpp L27](../../../../TracyX/tracyx/include/tracyx/Session.hpp#L27) ・ [TracyX/Session.cpp L299](../../../../TracyX/tracyx/src/Session.cpp#L299) ・ [TracyX/TracyXPanel.cpp L372](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L372) ・ [TracyX/Diagnostics.cpp L26](../../../../TracyX/tracyx/src/Diagnostics.cpp#L26) ・ [TracyX/Comparison.cpp L109](../../../../TracyX/tracyx/src/Comparison.cpp#L109)

<a id="t07"></a>

### T07　比較時に複数系列の値を混ぜる

**中優先度**　コード ／ 集計単位

Frame間隔は同一系列内で差を取るが、その後の分布は全系列共通。PresentもSwapChain別に選ばず、GPUはコマンドリスト単位の所要時間。フレームGPU時間とは異なる。

- **対応案**　系列・SwapChain・Queueのフィルターと標本単位を表示。フレーム集計は重複区間を考慮。
- **確認手順**　60／120 Hzの系列、2つのSwapChain、並列Queueで系列別分布と表示単位を検証。
- **根拠**　[TracyX/Comparison.cpp L25](../../../../TracyX/tracyx/src/Comparison.cpp#L25) ・ [TracyX/Comparison.cpp L40](../../../../TracyX/tracyx/src/Comparison.cpp#L40) ・ [TracyX/TracyXPanel.cpp L1010](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L1010)

<a id="t08"></a>

### T08　表示件数の上限に非表示レーンも影響

**低優先度**　コード ／ 上限

48レーン・2万件の表示制限により、一部を非表示にしても見たいイベントが切れる場合がある。

- **対応案**　レーンと表示範囲を先に絞り、打切り件数と上限を提示。
- **確認手順**　上限超過後に対象レーン以外を非表示。対象のイベント数が回復すること。
- **根拠**　[TracyX/TracyXPanel.cpp L1255](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L1255) ・ [TracyX/TracyXPanel.cpp L1277](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L1277)

<a id="t09"></a>

### T09　比較・Zone検索・Frame統計に同型の対数軸処理

**低優先度**　候補 ／ 重複

上流Tracy由来を含む3画面に類似の描画計算がある。固有の操作差や上流追従コストを含めて判断が必要。

- **対応案**　境界値テストを先に共用。仕様が一致する軸計算だけを切り出す。
- **確認手順**　ゼロ件、1件、最小と最大の一致、極端に異なる値で3画面を比較。
- **根拠**　[TracyX/TracyView_Compare.cpp L1592](../../../../TracyX/profiler/src/profiler/TracyView_Compare.cpp#L1592) ・ [TracyX/TracyView_FindZone.cpp L1421](../../../../TracyX/profiler/src/profiler/TracyView_FindZone.cpp#L1421) ・ [TracyX/TracyView_FrameStatistics.cpp L497](../../../../TracyX/profiler/src/profiler/TracyView_FrameStatistics.cpp#L497)

<a id="t10"></a>

### T10　現作業ツリーのCueFrameTrace.hppが未追跡

**中優先度**　条件 ／ 共有

今回のローカル状態には存在する。追跡済み差分だけを他PCへ移すと依存ヘッダが欠け得る。公開済みブランチの不具合とは断定しない。

- **対応案**　共有前に必要ファイル一覧を照合し、クリーンな取得内容からViewerと連携テストをビルド。
- **確認手順**　対象ヘッダを含む構成でViewer・連携テスト・CueEngineの有効／無効ビルドを確認。
- **根拠**　[TracyX/CueFrameTrace.hpp L1](../../../../TracyX/tracyx/include/tracyx/CueFrameTrace.hpp#L1) ・ [TracyX/CueFrameDetails.hpp L3](../../../../TracyX/profiler/src/tracyx/CueFrameDetails.hpp#L3) ・ [TracyX/CoreTests.cpp L5](../../../../TracyX/tracyx/tests/CoreTests.cpp#L5)
