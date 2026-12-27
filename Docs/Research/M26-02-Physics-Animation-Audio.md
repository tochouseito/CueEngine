# M26-02　物理・衝突・Trigger、アニメーション、オーディオの統合状況

[Issue #276](https://github.com/tochouseito/CueEngine/issues/276) の第7〜9分野。[第1〜3分野](M26-02-Save-Data-GameUI.md)、[第4〜6分野](M26-02-Scene-Components-Input.md)に続き、`release` の `b7bd03c` に [#275 のローカル変更](M26-01-Module-Boundaries.md)を含めた Windows x64、Native C++ で確認した。

## 結論

- **物理**　通常の壁との衝突、Trigger の出入り、Raycast は Play と製品 App で一致した。両方で、初回の更新で移動した Kinematic が壁を通り抜けた。1 Tick 待つか、移動前に Raycast を1回行うと壁で止まった。
- **アニメーション**　Play と製品 App で通知4回の内容と Tick、体格が異なる2体の X 座標45時点が一致した。一方、Inspector でイベントだけを編集すると、追加・変更・削除のいずれも変更として記録されず、保存後も元の値が残った。
- **オーディオ**　プロジェクトから読める音源でも、Script 内の ID だけで指定したものは製品の Pack に入らなかった。両方で再生要求は受理されたため、要求の成功だけでは判別できない。別に、実尺を超えるループ設定は保存・Cook を通過し、デコードで失敗した。

## 対応表の読み方

**実測** は今回の実行結果、**実装** はソースで確認した範囲。**未接続** は既存機能への標準経路が見当たらないもの、**未対応** は機能自体が見当たらないもの。**未検証** は動作を断定しない。**対象外** はその工程を必要としないもの。「共通試験」は両 Host の共通処理を単独で試したもの、「一時」は今回だけの検証用コピーを示す。

[PlayHost](../../Engine/Source/PlayHost/Main.cpp#L305) はゲーム DLL と Editor から届く Scene を使う。[Windows 製品 App](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L211) は静的リンクしたゲームコードと Cook 済みの AssetPack を使う。両方とも [GameSession](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L146) が各システムを接続する。

## 7　物理・衝突・Trigger

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| P1 形状と剛体 | Jolt。Box、Sphere、Capsule、Mesh、Box2D | Collider、RigidBody、質量、重力、Layer | 設定の汎用取得・形状差し替えは未対応 | 実測・Scene、Prefab、Cook | 実測・Box と Kinematic | 実測・同じ組み合わせ | Rig、物理テスト |
| P2 壁での停止と滑り | 移動範囲の形状判定と残りの移動量を計算 | Static の壁、Kinematic の移動体 | Transform に目標位置を書く | 開始位置と設定を保存 | 実測・通常停止、初回通り抜け | 実測・同じ結果 | Rig、一時、外部の Dungeon |
| P3 接触と Trigger | ペアごとに Enter／Stay／Exit を通知 | `isTrigger`、形状、配置 | `OnCollisionEnter/Stay/Exit` と `isTrigger` | 実測・Trigger 設定を保持 | 実測・通常の出入り成功、高速通過では通知なし | 実測・同じ結果 | 一時、Dungeon の拾得処理 |
| P4 問い合わせ | Ray、Sphere、Capsule、Overlap、Layer Mask | Collision Layer 0〜31 | `raycast`、`raycast_filtered`、各種形状判定 | Layer を保存 | 実測・Ray で Trigger を選別 | 実測・同じ距離 | 一時、Physics テスト |
| P5 動的剛体 | 重力、衝突応答、力、力積 | Dynamic、質量、重力の有無 | `add_force`、`add_impulse` | 初期設定を保存。実行中の速度は対象外 | 共通試験・落下と力 | 共通試験。製品単独の力積は未検証 | Physics テスト |
| P6 更新と容量 | 固定更新、Worker と Body 数の設定 | 標準画面からの調整は未接続 | 実行中の任意変更は未対応 | プロジェクト別設定なし | 実装・固定60 Hz | 実装・同じ設定 | GameSession テスト |

### P1・P5〜P6　設定できる範囲

- [Inspector](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L1397) から設定し、[Scene 定義](../../Engine/Source/Scene/Private/Scene.cpp#L962)を [World へ転写](../../Engine/Source/SceneRuntime/Private/SceneInstantiation.cpp#L221)する。RigidBody には Collider が必要。Mesh Collider はモデルが必要で、Static 専用かつ Trigger 不可。非 Static の剛体の子孫に Collider を置く構成にも制限がある。
- [Script の操作](../../Engine/Source/Script/Public/Script/GameObject.h#L163)で力や力積を加えられる。剛体の速度を直接取得・設定したり、Collider 定義を実行中に入れ替えたりする公開 API は見当たらない。[既存の物理試験](../../Engine/Tests/Runtime/PhysicsTests.cpp#L115)は形状の問い合わせ、力、平面拘束などを扱う。
- [固定更新](../../Engine/Source/WindowsHost/Public/WindowsHost/GameFramePolicy.h#L10)は描画 FPS と独立。[既定値](../../Engine/Source/Runtime/Public/Runtime/PhysicsSettings.h#L8)は Worker 最大2、Body 16,384、Body Pair 65,536、Contact 16,384、衝突計算1ステップ、滑りの反復最大3回。[CPU の空き枠](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L63)に応じて Worker を減らす。容量上限での負荷・挙動は未検証。
- **小さい形状の検証差**　等倍の Sphere で [Scene の正値検査](../../Engine/Source/Scene/Private/Scene.cpp#L949)と [Cook](../../cmake/CookGameAssets.ps1#L189)を通した。半径 0.00001 は両方で読めても、同じ World の初回更新で `Physics.collider.radius`。0.0001 と 0.5 は成功した。実行時は [Scale 適用後](../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L595)の寸法を [最小値](../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L67)と[比較する](../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L700)。これは Scene ファイルと Pack からの実体化試験であり、異常値での Host 起動は未検証。

### P2　初回だけ壁をすり抜ける

一時シーンに、それぞれ独立した通路を用意した。移動体と壁の Box は X 半幅0.5、中心は移動体 X=0、壁 X=2。Script が X=4 を要求し、Tick 3 で座標を照合した。意図した停止位置はおよそ X=1。

| 比較条件 | Play | Release 製品 App |
|---|---:|---:|
| Tick 1 で移動 | **4.000** | **4.000** |
| Tick 2 で移動 | 0.999 | 0.999 |
| Tick 1 の移動前に別の通路で Raycast を1回実行 | 0.999 | 0.999 |

[物理更新](../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L818)は Script 更新後に行う。初回に [Body を登録](../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L1341)するときには、既に移動後の座標になっている。[移動判定](../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L1406)の始点と終点が同じになり、経路上の壁を検査できない。[初回の問い合わせ](../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L951)は Body の構築・同期を先に行うため結果が変わる。Raycast は原因の切り分けに使った。ゲーム側に毎回要求する対策にはしない。

### P3〜P4　通常の出入りと、1 Tick で通過した場合

別の通路に X=2 の Trigger と X=8 の壁を置いた。両方とも X 半幅0.5。下表の結果は Play と製品 App で一致した。

| Tick | 操作 | 両方の結果 |
|---|---|---|
| 4〜7 | X=0 から X=2 に移動して留まり、X=5 へ | 4で Enter、5・6で Stay、7で Exit。すべて `isTrigger=true` |
| 9 | X=0 から +X に Raycast | 通常は壁まで7.5、Trigger を含めると1.5 |
| 10〜11 | X=5 → 0 へ1 Tick で横断 | X=0 に到達。Trigger の Enter／Exit は発生しなかった |
| 13〜15 | X=0 → 10 を要求 | X=6.999 で停止。壁の Enter と Stay は `isTrigger=false` |

[移動判定のフィルター](../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L383)で Trigger は移動を止めない。最終位置が重ならない高速通過を拾う用途には現状の通知だけでは足りない。[衝突対象](../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L70)は同じ2D／3D群で、少なくとも一方が非 Trigger の Moving。Inspector の Layer は [問い合わせの絞り込み](../../Engine/Source/Physics/Private/PhysicsSystem.cpp#L403) に使われ、物体同士の衝突可否を設定する表はない。[Exit 時の相手](../../Engine/Source/Script/Public/Script/Behaviour.h#L27)は既に失効している可能性がある。

## 8　アニメーション

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| A1 骨格とスキニング | ozz-animation、姿勢のサンプリング、頂点変形 | モデル、クリップ、再生設定、Bones 表示 | Mesh の再生を操作 | 実測・モデルと Scene を読込 | 実 GPU で2体を再生 | 実測・同じモデルで起動・描画 | Actors、Rig |
| A2 個別再生 | 個体ごとの再生時刻、速度、ループ | クリップ、開始時刻、速度、ループ | `play_animation`、`set_animation_playing`、`seek_animation` | 再生設定を保存 | 実測・一方だけ停止・再開 | 同じ Script で実行。停止中の姿勢の画素は未検証 | Actors |
| A3 移動とブレンド | Idle／Walk／Run、歩走同期と遷移 | 3クリップ、速度の境界、遷移時間 | `set_animation_speed` で移動速度を指定 | 実測・`mesh.locomotion` | 実測・Idle → Walk → Run → Idle | 実測・同じ Tick のイベント。各フレームの重みは未検証 | Actors |
| A4 部分・加算・単発 | レイヤー、関節マスク、重み、優先度 | レイヤー設定と関節ごとの重み | `play_animation` で単発動作を指示 | 実測・設定を保持 | 実測・単発の開始と復帰。加算は共通試験 | 実測・単発クリップのイベントあり | Actors、Sampling テスト |
| A5 イベント | クリップ・秒・イベント ID を順番に通知 | イベント欄あり。単独編集に不具合 | `on_animation_event` | 既存値の往復は成功。単独変更が反映されない | 実測・4回通知 | 実測・同じ内容と Tick | Actors、一時 |
| A6 Root Motion・足 IK | 移動を物理へ渡し、接地を補正 | ルート、足首、補正量など | 再生指示から利用。個別の IK 目標設定は未対応 | 実測・Rig 設定を保持 | 実測・IK 有無、段差、斜面、壁 | 実測・IK ありの位置を比較。足先の見た目は未検証 | Rig、RigNoIK |
| A7 リターゲット | 体格の異なる骨格に動作を適用 | モデル間の変換設定 | 変換後のクリップを再生 | `.cueretarget` を利用 | 実測・2体の歩行、攻撃、復帰 | 実測・異なる体格の2体の移動 | Walker、Shorter |

### A1〜A4・A7　制作と実行の範囲

- [モデル取り込み](../../Engine/Source/ModelImport/Private/ObjImporter.cpp#L1919)と [Mesh 設定](../../Engine/Source/Scene/Public/Scene/Scene.h#L36)を [実行時の Component](../../Engine/Source/SceneRuntime/Private/SceneInstantiation.cpp#L164) へ渡す。DX12 の [スキニング条件](../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L187) は Classic かつ非 Deferred。対象外では [警告を出す](../../Engine/Source/Renderer/DX12/Private/DX12SceneRenderer.cpp#L13102)。今回の比較は Classic／Forward に限定した。
- [Inspector の移動設定](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L861)は待機・歩行・走行の3状態。[実行時の選択](../../Engine/Source/Runtime/Public/Runtime/Components/MeshRendererComponent.h#L417)にはゲームが与える移動速度を使う。任意の条件を書いて遷移を組み立てるステートマシンや Blend Tree の視覚編集は未対応。
- [レイヤーとマスク](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L498)には、通常ブレンド・加算・指定部位・単発の重ね合わせがある。[設定上限](../../Engine/Source/RenderData/Public/RenderData/AnimationPlayback.h#L27)はイベント512件、レイヤー32、マスク1つにつき1,024関節。実行中の再生指示は [Behaviour](../../Engine/Source/Script/Public/Script/Behaviour.h#L246) から行う。
- [Actors の制御例](../../Engine/Tests/EditorHost/Fixtures/Actors/Source/Locomotion.cpp#L29) では Tick 40 で 1.5 m/s、110 で 4 m/s、180 で停止。別個体を Tick 25〜75 で一時停止し、Tick 85 で単発動作を指示した。[Play の描画データ](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.cpp#L563)で独立再生、停止・再開、ブレンド、単発動作と復帰を確認した。
- [Rig の制御例](../../Engine/Tests/EditorHost/Fixtures/Rig/Source/DirectionalLightsCamera.cpp#L18)は Walker の歩行・攻撃を別体格の Shorter に適用。Play でクリップ番号の組み合わせが 0／2 → 1／3 → 0／2 と変わった。設定済みのモデルと変換定義を使い、リターゲットの新規作成操作は試していない。

### A5　すでに記録されたイベントの再生と、新しい編集の差

[Actors の Scene](../../Engine/Tests/EditorHost/Fixtures/Actors/Content/Scenes/Locomotion.cuescene#L14)を使って、イベントの **クリップ番号・イベント ID・Tick** を照合した。Play、Release 製品 App とも `(1,11,45) → (3,33,96) → (1,11,105) → (1,11,165)` で、Tick 271 の終了記録まで一致した。

一方で、[Inspector のイベント編集](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L604)が送る `EditorApplication::set_component_values` を使い、同じ初期状態から下記の4操作を個別に試した。いずれも API は成功を返した。

| 操作 | 変更ありの印／改訂番号の更新 | 保存・再読込後 |
|---|---|---|
| 先頭の ID 11 を44に変更 | なし／なし | **11 のまま** |
| 3件から4件へ追加 | なし／なし | **3件のまま** |
| 3件すべて削除 | なし／なし | **3件のまま** |
| ID 変更と同じ要求で移動アニメーション設定も解除 | あり／あり | 44 に更新 |

[Editor の変更判定](../../Engine/Source/Editor/Private/EditorApplication.cpp#L2009)がモデル、Mesh 番号、再生設定、移動設定を比較し、`animationMarkers` を比較せずに戻る。[Scene の保存処理](../../Engine/Source/Scene/Private/Scene.cpp#L2066)にはイベントを書き込む経路がある。通常の保存だけでは失われた編集を取り戻せない。両 Host に共通する制作段階の問題。

### A6　移動・物理・接地の順序

[GameAnimation](../../Engine/Source/GameRuntime/Private/GameAnimation.cpp#L63) は Script 更新後、物理更新前に Root Motion を反映する。物理の確定後に [足の接地補正](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L345) を行う。Play で [両足首の指定を外した比較](../../Engine/Tests/EditorHost/AnimationIntegrationTests.ps1#L26)も実施した。

| 検証 | Play | Release 製品 App |
|---|---|---|
| Actors | 4イベントと Tick 271 の終了記録 | 同じ5行。330フレームを描画し正常終了 |
| Rig | 段差・斜面・接地・壁の項目すべて成功 | 500フレームを描画し正常終了。Tick 10〜450 の10 Tick ごと、45時点で2体の X 座標の記録が一致 |
| RigNoIK | 段差・斜面・接地補正なし。壁での停止は維持 | IK なしの製品比較は未実施 |

Rig の Tick 400〜450 では、両方の個体が両 Host で X=1.114 を維持した。比較したのは Script 出力の精度での X 座標。加えて、[元モデルと Cook 後の姿勢比較](../../Engine/Tests/Assets/SkeletalAnimationTests.cpp#L367)で、各クリップの先頭から末尾まで121時点をサンプリングした。Actors は1,936件、Rig は6,534件、合計 **8,470件の関節行列が完全一致**した。個別クリップの比較であり、実行中のブレンド・IK 適用後の全関節や画素を比較したものではない。

## 9　オーディオ

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| SND1 音源の取り込み | PCM WAV、Ogg Vorbis | Assets で取り込み | `AudioRef` で指定 | `.cuesound` に Asset ID・相対パス・ループ範囲 | 実測・WAV をプロジェクトから取得 | 実測・参照済み WAV を Pack から取得 | 一時、AssetCatalog テスト |
| SND2 ループ | PCM フレーム単位。終了0は末尾 | 開始・終了フレーム | 任意の再生範囲指定は未対応 | 実測・範囲を保持。実尺との検査不足 | 実測・範囲外はデコード失敗 | 実測・同じ失敗 | 一時 |
| SND3 Audio Source | 起動時に有効な音源を Bgm へ送る | Clip、音量、自動再生、ループ | 配置済み音源の個別操作は未対応 | 実測・Scene の設定を復元 | 共通試験・起動時の要求 | 同じ起動処理。追加 Scene に制限 | Dungeon、GameSession テスト |
| SND4 Script 効果音 | 非同期要求、Sfx で単発再生 | 音源を公開プロパティに割り当て | `play_sound` | ID の直書きは依存一覧に載らない | 実測・参照ありと直書きの両方を取得可能 | 実測・直書きのみの音源は収録されず | 一時、Dungeon |
| SND5 音量 | Master／Bgm／Sfx の3バス | 音源単位の初期音量 | `set_audio_volume` | バス音量の自動保存なし | 実測・3バスの要求を受理 | 実測・同じ結果 | Dungeon が独自に永続化 |
| SND6 Effect の音 | 時刻をまたいだ音声ノードを Sfx へ送る | EffectEditor で設定・試聴 | Effect 再生と連動 | 実測・音声参照を保持 | 共通試験・発音要求回数を確認 | 共通処理。単独の製品再生は未検証 | Effect・GameSession テスト |
| SND7 デバイスと空間音響 | Windows 出力、無音継続、内部の出力切替 | ゲーム用の出力指定は未接続 | `hardware_status` で状態取得 | 個別出力の保存なし | 実測・出力有効 | 実測・出力有効 | Endpoints、SessionAudio テスト |

### SND1〜SND2　取り込みとループの境界

[取り込み](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L4050)の [既定上限](../../Engine/Source/Assets/Public/Assets/AudioClip.h#L14) は PCM WAV が16 MiB、Ogg Vorbis が1 GiB。[ループ編集](../../Engine/Source/EditorUi/Private/AssetBrowser.cpp#L812)、[設定保存](../../Engine/Source/Assets/Private/AssetCatalog.cpp#L2455)、[Cook](../../cmake/CookGameAssets.ps1#L339) と [Windows デコーダー](../../Engine/Source/Audio/Windows/Private/AudioDecode.cpp#L54)で検査範囲が異なる。

[既存試験の無音 WAV](../../Engine/Tests/Platform/AudioEndpointTests.cpp#L19)（8 kHz、モノラル、16 bit、8 PCM フレーム）を使い、`import_audio → set_audio_loop` で保存。次にプロジェクト側の ResourceManager と Cook した Pack から同じ音源を読み、`decode_wave` を呼んだ。

| 開始・終了 | 保存と Cook | プロジェクトからデコード | Pack からデコード |
|---|---|---|---|
| 1・0 | 成功 | 成功 | 成功 |
| 8・0 | 成功 | `Audio.clip.loop_range` | `Audio.clip.loop_range` |

開始8は末尾と同じ位置なので再生可能な範囲が空になる。再生側でループを無効にしても、デコード時にこの不正な範囲が検査される。設定画面で実尺と照合し、Cook でも再検査する必要がある。

### SND3〜SND5　要求と実際の読み込みを分けて判定する

[Play](../../Engine/Source/WindowsHost/Private/ProjectSceneAssets.cpp#L558) はプロジェクトを参照し、[製品 App](../../Engine/Source/WindowsHost/Private/ProductSceneAssets.cpp#L78) は Pack を参照する。両方で同じゲーム Script から音量と再生を要求した。AudioOutput は有効で、Master 0.5、Bgm 0.7、Sfx 0.3 の設定と2件の再生要求を両方で受理した。

| 指定方法 | プロジェクト側 | 製品側 |
|---|---|---|
| 起動 Scene の Audio Source からも参照する WAV | 読込・デコード成功 | 今回ビルドした App の Pack でも成功 |
| `play_sound(AudioRef{…})` のコードだけが参照する別の WAV | 読込・デコード成功 | 同じ App の Pack で `AssetPack.missing_asset` |
| 直前の WAV の ID を Scene に `script.…property.pickupSound=asset:…` として追加 | 同じ元データ | 追加の Cook 比較で収録・デコード成功 |

[収録対象の選択](../../cmake/CookGameAssets.ps1#L1185)は [Scene に保存された Script 参照](../../cmake/CookGameAssets.ps1#L1243) などをたどる。C++ の文字列だけでは参照が伝わらない。**現状は音源を `AudioRef` の公開プロパティに割り当て、Scene を保存してから製品ビルドする**。実行時に ID を組み立てる用途には、追加収録する Asset を明示する手段が必要になる。

[Script の再生](../../Engine/Source/Script/Public/Script/Behaviour.h#L133) は [GameSession](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L126) を通して要求を渡す。[受付時](../../Engine/Source/Audio/Windows/Private/WindowsAudioSystem.cpp#L474)にはファイルを読まず、[後続処理](../../Engine/Source/Audio/Windows/Private/WindowsAudioSystem.cpp#L785) が失敗を診断する。無音継続時も有効な要求は成功扱いとなる。今回確認したのは要求、収録、読み込み、デコードまでで、実際の音量や聴こえ方は測っていない。

### SND3・SND6〜SND7　再生の寿命と出力

- [Audio Source](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L1574) は [Script 初期化後に起動 Scene の有効な音源を Bgm へ送る](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L193)。[追加 Scene と動的 Prefab](../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L656)では自動再生せず、[起動 Scene の解放](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L267)でも音が継続する可能性を警告する。追加 Scene の寿命に合わせて個別停止する機能が不足している。
- [EffectEditor の試聴](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L268)と [ゲーム実行](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L359)は [音声ノードの発火処理](../../Engine/Source/GameRuntime/Private/EffectAudio.cpp#L142)を共有する。一度発音した音を Effect の停止と同時に個別停止する制御はない。
- [Windows の出力基盤](../../Engine/Source/WindowsHost/Private/SessionAudio.cpp#L9)は両 Host で共通。[固定上限](../../Engine/Source/Audio/Windows/Private/WindowsAudioSystem.cpp#L30)は Bgm 4、Sfx 28、待ち要求64。ストリームは4,096フレーム×3。標準のゲーム Script から音ごとの停止・一時停止・状態照会を行う Handle や、Listener、距離減衰、方向、遮蔽を扱う3D音響は未対応。内部の出力先切り替えは [実機テスト](../../Engine/Tests/Platform/AudioEndpointTests.cpp#L43) で確認した。

## 対応の優先順位

調査に基づく提案。修正と新規機能は今回の変更に含めていない。

| 順 | 区分・担当 | 対応案 | 完了を判断するテスト |
|---|---|---|---|
| 1 | 不具合・Physics／GameSession | 最初の移動指示より前の姿勢を保持し、初回の衝突判定に使う。実行中に追加した Body でも初期姿勢を扱えるようにする | P2 の3条件で同じ位置に停止。追加 Scene、動的 Prefab、Root Motion でも比較 |
| 2 | 不具合・Editor | Mesh の変更判定にイベント一覧を含め、保存する項目と比較する項目を一致させる | A5 の追加・変更・削除で履歴が増え、Undo／Redo、保存・再読込、両 Host の通知まで一致 |
| 3 | 既存機能の接続・Assets／Cooker | 音源の依存一覧を製品ビルド前に確認できるようにする。コードだけが参照する Asset の明示収録方法を用意する | SND4 の3経路を試し、対象外なら何が欠けたか診断。単なる要求成功を合格条件にしない |
| 4 | 重複検証の統一・Scene／Physics／Assets | 使用可能な形状寸法と音源の範囲を共通化し、編集・Cook で原因を示す。実行時の最終検証も維持 | 半径 0.00001／0.0001、8フレーム音源の開始1／8で制作時と実行時の判定が一致 |
| 5 | 新規開発・Physics | 高速通過を検出する Trigger を選択可能にする。問い合わせ用 Layer と衝突の組み合わせを分ける | 1 Tick で横断したときの Enter／Exit 順序、通常接触との重複、2D と3Dの分離を確認 |
| 6 | 新規開発・Audio／GameRuntime | 再生単位の Handle と状態・停止を先に導入し、Scene 所有、追加分の自動再生、3D音響へ拡張 | 同じ Scene を2つ開き、片方を閉じても残りの音を止めない。出力喪失時も進行を維持 |
| 7 | 新規開発・アニメーション制作 | 既存の再生・マスク・遷移処理を使い、任意の状態遷移や Blend Tree を視覚編集できるようにする | 現在の Actors と同じ遷移・通知を編集したグラフから再現 |

### 重複と移行

- [#275 の境界整理](M26-01-Module-Boundaries.md)に沿い、Jolt の Body、ozz の姿勢、Windows の音声デバイスの所有は各実装に残す。物理・アニメーション・音声要求は既に GameSession を共用する。重複しているのは主に編集時の変更比較と、保存・Cook・実行での検証。今回の範囲に即時廃止できる旧 Script API は特定していない。
- [#280 リフレクション](https://github.com/tochouseito/CueEngine/issues/280) に Collider の条件、イベント配列、関節とクリップの参照、`AudioRef` の型・依存関係を引き継ぐ。Inspector の変更判定、シリアライズ、Cook で同じ項目を扱えるようにする。
- [#281 CueRuntime](https://github.com/tochouseito/CueEngine/issues/281) に初回の物理同期、`OnCollision*` と `on_animation_event` の通知順、再生要求と非同期失敗の区別を引き継ぐ。今回の Tick と座標を移行前後の比較に使う。

## 検証範囲

既存の Windows x64 Debug ビルドで関連 CTest **33件全件成功、スキップ0件、152.36秒**。[物理](../../Engine/Tests/Runtime/PhysicsTests.cpp#L214)、[Editor の剛体設定](../../Engine/Tests/Editor/EditorApplicationTests.cpp#L191)、[衝突通知](../../Engine/Tests/Script/ScriptRuntimeTests.cpp#L2282)、[Scene の設定往復](../../Engine/Tests/Scene/SceneRenderComponentsTests.cpp#L174)、[アニメーション](../../Engine/Tests/Assets/SkeletalAnimationTests.cpp#L42)、[音源の取り込み](../../Engine/Tests/Assets/AssetCatalogTests.cpp#L240)、[無音継続](../../Engine/Tests/Platform/SessionAudioTests.cpp#L20)、[音声ノードの発火](../../Engine/Tests/Runtime/GameSessionTests.cpp#L508)などを含む。

```powershell
ctest --preset windows-vs2026-debug -j 1 --output-on-failure -R '^Cue\.(Runtime\.(World|GameSession|GameStartup|Simulation|Physics)|Scene\.(RenderComponents|Core|Instantiation|Prefab|PrefabPack|FileLoading|Script)|Assets\.(Catalog|ResourceManager|GlbImporter)|Animation\.Sampling|Audio\.Endpoints|Editor\.(Script|ScriptUi|SceneViewDebug|AssetBrowser|Document|Ui|Application|EmbeddedPlay|EffectPlay)|Script\.(Runtime|Sdk)|Renderer\.(SceneExtraction|DX12\.SkeletalAnimation)|GameRuntime\.SceneStreaming|WindowsHost\.(SessionAudio|ProductSceneAssets))$'
```

**33件とは別の比較**　[同梱の統合試験](../../Engine/Tests/EditorHost/Fixtures/README.md)をコピーして実行した。各試験は独立したフォルダーを使用した。

```powershell
pwsh -NoProfile -File Engine/Tests/EditorHost/AnimationIntegrationTests.ps1 -Mode Actors -VcpkgRoot C:/src/vcpkg
pwsh -NoProfile -File Engine/Tests/EditorHost/AnimationIntegrationTests.ps1 -Mode Rig -VcpkgRoot C:/src/vcpkg
pwsh -NoProfile -File Engine/Tests/EditorHost/AnimationIntegrationTests.ps1 -Mode RigNoIK -VcpkgRoot C:/src/vcpkg
```

- [EditorHost の試験](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.cpp#L417) は実 GPU を指定。Actors と Rig では同じ一時プロジェクトから `cue-app` プリセットで構成し、`Cue.GameAppPackage` を Windows x64 Release でビルド。`CUE_ANIMATION_OBSERVATION` と `CUE_RIG_OBSERVATION` をそれぞれ別ファイルに設定し、`--frames 330` と `--frames 500` で起動した。比較は同じ Tick 区間に限定した。姿勢の比較は `CueSkeletalAnimationTests.exe <Content ディレクトリ> <Assets.cuepak のパス> --compare-pack` で行った。
- Actors の一時コピーに P2〜P4 と SND4 の条件を追加し、初回問い合わせなし・ありの2回ずつ Play と製品 App を実行。いずれも同じ入力条件で Script の記録は両 Host で全行一致。既存の CTest と上記の3コマンドには、この追加試験、極小形状、単独のイベント編集、音声収録条件の比較は含まれない。
- 外部の Dungeon は `Assets/Source/PickupTrigger.cpp`、`DungeonRun.cpp`、`DungeonUi.cpp`、`DungeonStorage.cpp` と `Assets/Content/Scenes/DungeonRun.cuescene` で Trigger、音源参照、バス音量の保存例を確認した。Dungeon 自体の再ビルドは行っていない。

**未検証**　全 Inspector 操作の手動再現、全アニメーションの画素比較、別描画経路、製品版の IK 無効ケース、実音の聴取と音量測定、長時間の Ogg ストリーミング、実デバイスの抜き差し、オブジェクト数・同時発音数の上限試験。Editor のイベント編集は UI が使う変更要求を直接検査した。
