# M26-02　エフェクト・パーティクル、マテリアル・テクスチャ、アセット管理・非同期読み込みの統合状況

[Issue #276](https://github.com/tochouseito/CueEngine/issues/276) の第10〜12分野。[第1〜3分野](M26-02-Save-Data-GameUI.md)、[第4〜6分野](M26-02-Scene-Components-Input.md)、[第7〜9分野](M26-02-Physics-Animation-Audio.md) に続き、`release` の `b7bd03c` に [#275 のローカル変更](M26-01-Module-Boundaries.md) を含めた Windows x64、Native C++ で確認した。

## 結論

- **エフェクト**　起動 Scene に割り当てた ArcBeam は Play と Windows 製品 App の両方で再生を開始できた。親の開始遅延を含むタイムラインと、全体カーブが基準にする時間が一致しない。入力名の誤記も成功扱いになる。
- **マテリアル**　Script で動的に指定した色は届いたが、同時に指定した画像は埋め込み Play と Debug Play で Editor の受信時に欠落した。製品 App は120フレームを描画し、118回の描画データ公開時に画像の適用を記録した。
- **アセット管理**　共有読込、取消、製品の予算超過・再読込は動作した。コード内の ID だけで要求した画像は Play で成功し製品で失敗。逆に、Script の公開欄に組み込み Cube を指定すると Cook が誤って拒否した。参照切れの Scene／Prefab は Cook を通過した。

## 対応表の読み方

**実測** は今回実行した範囲、**共通試験** は両 Host が使う部品単体での確認。特記のない実装・制約は現在のソースを調べた結果。**未接続** は基盤があるが標準の操作経路が見当たらないもの、**未対応** は該当する機能が見当たらないもの、**未検証** は実行結果を確認していないもの。「一時」は専用の検証プロジェクトを指す。

比較したのは [Editor に埋め込む Play](../../Engine/Source/PlayHost/Main.cpp#L445) の Debug ゲーム DLL と、同じプロジェクトからビルドした [静的リンクの Windows Release App](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L225)。エフェクト専用プレビューと独立ウィンドウの Play は区別した。

## 10　エフェクト・パーティクル

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| F1 定義と階層 | Group、Emitter、点・スポットライト、音声、子 Effect | Assets から作成・編集、親子、継承、Undo／Redo | 定義の変更・子の直接操作は未対応 | 実測・`.cuefx` の往復、旧形式の読込 | 実測・旧形式と新形式を同時に再生 | 実測・Pack の8ノードを原本と比較 | ArcBeam、SparkArc |
| F2 放出と描画 | 単発・連続・ループ、Compute Shader 更新、6種類の描画形状 | 放出時刻、寿命、形状、色、ブレンド、衝突 | 外部入力に結んだ値を上書き | 定義に保存。再生中の粒子は対象外 | 実測・Beam、発生器5個、点光源2灯 | 実測・ArcBeam を起動、全形状比較は未検証 | ArcBeam、描画テスト |
| F3 モジュールとカーブ | Effect・Emitter・Particle の各段階、式、補間、乱数 | スタック、ノード、入力値、プレビュー | `set_effect_parameter`、`clear_effect_parameter` | 実測・モジュールの往復。実行時入力は保存しない | 実測・入力名で発光値が変化 | 実測・設定要求。個別値の読出しは未対応 | Pulse、ArcBeam |
| F4 時間制御 | 再生時刻、速度、Seed、再生世代を個体ごとに保持 | タイムライン、シーク、ループ区間、Solo | 再生・停止・一時停止・再開・シーク・速度・Seed | 初期の自動再生を保存。シーク位置は対象外 | 実測・再生／一時停止／シーク／再開を受理 | 実測・同じ操作を受理 | 一時、GameSession 試験 |
| F5 Object への配置 | `EffectComponent` を生成、World の姿勢を反映 | Inspector で Effect と自動再生を設定 | 既存 Component を操作。定義の差し替えは未接続 | Scene v17、Prefab v13 から ID と自動再生を保存 | 実測・起動 Scene は成功。動的 Prefab は既報の差あり | 実測・起動 Scene 成功。動的 Prefab は前回成功 | 一時、第4分野 |
| F6 子の依存と描画予算 | 子定義・画像・モデル・音声の解決、距離・優先度による削減 | 子ノードと製品の粒子予算を設定 | 割当結果の照会は未対応 | 定義と App 設定は別保存 | 専用プレビューの予算は独立。深度衝突は床で代用 | Cook で依存を再帰収録。全組み合わせは未検証 | SparkArc、EffectAdvanced 試験 |

### 制作から再生まで

- [Assets で作成](../../Engine/Source/EditorUi/Private/AssetBrowser.cpp#L315) → [EffectEditor](../../Engine/Source/EditorUi/Private/EffectEditor.cpp#L369) で編集・保存 → [Inspector](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L1607) で割り当てる。専用プレビューは [編集中の定義](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2150) を使う。Play は [現在の Scene](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L3669) と [ディスク上の定義](../../Engine/Source/WindowsHost/Private/ProjectSceneAssets.cpp#L628) を使うため、`.cuefx` の保存が必要。製品ビルドには [未保存の確認](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2776) がある。この操作差はコードで確認した。
- [Scene に書く値](../../Engine/Source/Scene/Private/Scene.cpp#L2183) と [再生中の状態](../../Engine/Source/Runtime/Public/Runtime/Components/EffectComponent.h#L14) は別。両 Host の [GameSession](../../Engine/Source/GameRuntime/Private/GameSession.cpp#L321) が時刻、発音、描画抽出を処理する。Play では [発生器を転送](../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L2702) し、製品では [Cook 時に子の依存まで収録](../../cmake/CookGameAssets.ps1#L1213) する。動的 Prefab の Effect と UI 画像の依存漏れは [第4分野](M26-02-Scene-Components-Input.md#L37) に再現記録がある。
- [描画形状](../../Engine/Source/RenderData/Public/RenderData/EffectRenderMode.h#L6) は Sprite、Mesh、Trail、Ribbon、Beam、Ring。[1定義32ノード、ネスト8段、発生器ごとに65,536粒子](../../Engine/Source/Assets/Public/Assets/EffectAsset.h#L26)。[抽出](../../Engine/Source/SceneRuntime/Private/EffectSampling.cpp#L271) の上限は [128発生器](../../Engine/Source/RenderData/Public/RenderData/RenderScene.h#L104)・[262,144粒子](../../Engine/Source/RenderData/Public/RenderData/EffectParticleSettings.h#L56)。その後 [描画予算](../../Engine/Source/Renderer/DX12/Private/DX12EffectBudget.inl#L119) を適用するため、抽出時点で落ちた発生器は後段の優先度で復活しない。[深度衝突](../../Engine/Shader/Hlsl/SceneParticles.hlsl#L251) は表示面を使い、物理 Collider との接触は判定しない。

### 再現した差と不足

**F3・F4　親の開始遅延が全体カーブの長さに入らない。** 親 Group の寿命欄は既定の1秒、子は寿命4秒の単発 Emitter。子の `EffectUpdate` で Size を `Set`、線形キーを (0, 1) と (1, 3) にした。保存・再解析したデータを使い、[タイムラインの長さ計算](../../Engine/Source/EditorUi/Private/EffectTimeline.cpp#L50) を一時試験に抜き出して [実行時の抽出](../../Engine/Source/SceneRuntime/Private/EffectSampling.cpp#L155) と比較した。

| 親の開始遅延 | 表示上の全長 | 再生位置 | 全長を基準にした Size | 抽出された Size |
|---:|---:|---:|---:|---:|
| 0秒 | 4秒 | 3秒 | 2.50 | 2.50 |
| 2秒 | 6秒 | 3秒 | 2.00 | 2.50 |
| 2秒 | 6秒 | 3.5秒 | 2.17 | 2.75 |

開始時刻の継承自体は動く。全体の進捗率を求めるときに各ノード単独の終端の最大値を使うため、[EffectUpdate のカーブ](../../Engine/Source/Assets/Private/EffectModule.cpp#L634) が先に進む。両 Host と専用プレビューに共通する計算で、タイムラインの目盛りと評価がずれる。親の遅延、Group の除外、子のイベント期間を含む終端計算を共通化する。

**F3・F5　設定成功から有効な入力か判断できない。** [ArcBeam の白い芯](../../Samples/RotateCube/Content/Effects/ArcBeam.cuefx#L63) に `Powre=2` と誤って指定しても成功し、Debug Play の Tick 5 で発光値は既定の2。16回目の更新から `Power=2` を指定すると Tick 35 で4になった。負のシークは拒否された。[名前の検証](../../Engine/Source/ScriptRuntime/Private/ScriptEffect.cpp#L17) は書式・件数が中心で、[入力の照合](../../Engine/Source/Assets/Private/EffectModule.cpp#L519) は評価時。Editor で入力候補と未使用名の警告を出し、[Script の再生操作](../../Engine/Source/Script/Public/Script/GameObject.h#L185) に再生状態・完了の照会を加えたい。空の ID は [描画時に除外](../../Engine/Source/SceneRuntime/Private/RenderSceneExtraction.cpp#L371) される。

[ArcBeam](../../Samples/RotateCube/Content/Effects/ArcBeam.cuefx)、[SparkArc](../../Samples/RotateCube/Content/Effects/SparkArc.cuefx)、[Pulse](../../Samples/RotateCube/Content/EffectModules/Pulse.cuefxmodule) は同梱。起動 Scene に配置する手順が必要。[両作品を組み合わせた試験](../../Engine/Tests/EditorHost/EditorEmbeddedPlayTests.cpp#L258) は発生器14個、点光源4灯、衝突元、寿命テーブルを検査する。

## 11　マテリアル・テクスチャ

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| M1 画像の登録 | PNG、DDS、色空間、Mip、Cubemap | Assets で sRGB／Linear とパノラマ変換を指定 | `TextureRef` で登録済み ID を指定 | `.cuemeta` が ID と設定を保持 | 実測・PNG は RGBA8、1段 | 実測・同じ画像を BC7、8段で収録 | 一時、TextureCache 試験 |
| M2 材質の作成・基本色 | `.cuemat` に RGBA と任意の Base Color Texture | モデル取り込み時に生成、色は編集可。新規単体作成・画像の選択と解除は未接続 | 色の上書きと解除 | Apply で材質ファイルを更新 | 実測・色と材質 ID が届く | 実測・材質読込と色の設定成功 | Marker、一時 |
| M3 透過と反射 | Opaque／Masked／Translucent、Metallic、Roughness、法線、AO、発光、異方性、コート、布 | 反射パラメーター、各種マップ、透過モードと閾値 | 係数・各マップの直接変更は未対応 | 取り込み値と手動 Alpha 指定を区別 | 共通試験・Masked と複合材質 | 共通描画を使用。全設定の製品画素は未検証 | GLB、AlphaMask、SceneRenderer 試験 |
| M4 Object と Slot | MaterialComponent と描画区画ごとの解決 | Inspector で材質、デカール、Slot を選択 | `set_material`、`set_material_async`、解除。Slot 別指定は未対応 | 実測・Cube の ID を再読込。Slot も保存可能 | 実測・Cube の設定と要求成功 | 実測・同じ材質を取得、適用要求成功 | 一時、モデル取込試験 |
| M5 実行時の画像差し替え | MeshRenderer が CPU 画像を保持、Snapshot へ渡す | Script の Texture 参照欄から選べる | `set_base_color_texture`、`clear_base_color_texture` | 実行中だけ有効 | **実測・要求成功後も受信値なし** | **実測・GPU 登録後に適用** | 一時、ScriptRuntime 試験 |
| M6 GPU 登録・再利用 | TexturePool と Material テーブル、転送と世代管理 | 製品向けに GPU 画像予算を設定 | CPU 読込状態を確認可能。GPU 適用状態は未接続 | App 設定を保存 | 製品の段階転送とは別経路 | 実測・動的な適用をフレーム単位で記録 | ProductAssets、一時 |

### 実行時に色は変わるのに、画像が変わらない理由

1. [Script API](../../Engine/Source/Script/Public/Script/GameObjectRef.h#L91) から Texture を指定すると、[ScriptSystem](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp#L704) が型と完了を確認し、[描画抽出](../../Engine/Source/SceneRuntime/Private/RenderSceneExtraction.cpp#L150) が `textureOverride` を持つ。要求を解放しても画像が生きるところまで [既存試験](../../Engine/Tests/Script/ScriptRuntimeTests.cpp#L748) で確認した。
2. 埋め込み Play の [送信](../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L2539) と [受信](../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L942) は材質 ID、色、Slot を扱い、上書き画像の ID を扱わない。実GPUで通常 Play と Debug Play の両方を調べた。Editor が受けた値は `Marker` の ID、`baseColorOverride.r=0.65`、`textureOverride=null`。元の Marker は [単色で画像なし](../../Engine/Tests/EditorHost/Fixtures/Actors/Content/Materials/Marker.cuemat#L1)。画像を反映するための別の材質 ID にも変わらなかった。
3. 製品は [必要な画像と材質の組を集め](../../Engine/Source/WindowsHost/Private/RuntimeSceneTextures.cpp#L189)、[GPU 側の世代が一致してから](../../Engine/Source/WindowsHost/Private/RuntimeSceneTextures.cpp#L303) 合成した材質 ID に置き換える。[適用フレーム数](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L645) は置き換えと描画データの公開に成功した回数。色の画素一致や、全 Slot への適用を証明する値ではない。

修正では Play に画像の永続 ID を渡し、Editor 側で解決して製品と同じ材質切り替え処理を使う。プロセス間で CPU ポインターは共有しない。元に戻す操作、読込中の再指定、Scene 破棄、転送失敗も試験に含める。独立ウィンドウの [PlayHost](../../Engine/Source/PlayHost/Main.cpp#L737) でも同じ変換は確認できず、こちらは実行未検証。

### 制作時の制約

- [既存材質の編集欄](../../Engine/Source/EditorUi/Private/AssetBrowser.cpp#L1085) は Base Color の **色**、Metallic／Roughness の画像、[法線・遮蔽・発光・反射特性](../../Engine/Source/EditorUi/Private/AssetBrowser.cpp#L1008) を扱う。[適用先](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L4320) に Base Color の **画像** を指定する項目が見当たらない。新規の単色材質を作って任意の PNG を貼る操作までを Editor 内で完結させたい。
- [Slot 解決順](../../Engine/Source/Renderer/DX12/Private/DX12SceneMeshes.cpp#L269) は個別の差し替え → `default` の場合だけ Object の材質 → 元の区画の材質。UUID の Slot だけを持つモデルでは Object 全体への `set_material` が成功しても既存 Slot を置き換えられない。これは上の Cube での転送漏れとは独立した制約。Slot 別 API と適用先の確認が必要。
- [PNG のプロジェクト読込](../../Engine/Source/WindowsHost/Private/ProjectSceneAssets.cpp#L144) と [製品 Cook](../../cmake/CookGameAssets.ps1#L1424) はデータ表現が異なる。今回の 128×128 sRGB 画像は RGBA8・1段・65,536 B と BC7・8段・21,872 B。いずれも `mip_bytes()` のサイズで、GPU の確保量ではない。製品は縦横が4の倍数かで圧縮形式を選ぶ。遠景や遮蔽境界を比べるには Cook 後の画像でプレビューする手段が必要。
- 既存の [材質データ](../../Engine/Source/Assets/Public/Assets/AssetCatalog.h#L66)、[Alpha 選択](../../Engine/Source/EditorUi/Private/AssetBrowser.cpp#L949)、[Inspector](../../Engine/Source/EditorUi/Private/TransformInspectorPanel.cpp#L1010)、[Scene 保存](../../Engine/Source/Scene/Private/Scene.cpp#L2104) はつながっている。[Base Color の画像検証](../../Engine/Source/Assets/Private/AssetCatalog.cpp#L1802) は存在確認が中心で、[他のマップ](../../Engine/Source/Assets/Private/AssetCatalog.cpp#L1662) と異なる。Cubemap は [GPU 登録で拒否](../../Engine/Source/Renderer/DX12/Private/DX12TexturePool.cpp#L275) されるため、編集・Cook 時にも二次元かを照合したい。Cubemap の誤指定はコード調査のみ。
- 今回の実行例は既存の Marker を同じ ID で再指定したため、別材質への完全な切り替えは未検証。

## 12　アセット管理・非同期読み込み

| 機能 | Engine 内部 | Editor での設定 | Script API | 保存・再読込 | Play | Windows 製品 App | サンプル |
|---|---|---|---|---|---|---|---|
| R1 登録と再取り込み | Catalog が ID、種別、依存を管理。モデルは区画、Slot、LOD を保持 | Assets の登録、再取り込み、材質の保持・更新 | 実行時のインポートは対象外 | 実測・OBJ、GLB、FBX の再取り込み試験 | 登録済みのファイルを参照 | Cook 済みモデル・材質を使用 | ObjImporter、GlbImporter 試験 |
| R2 収録対象の決定 | Scene、Prefab、材質、モデル、子 Effect をたどる | Inspector の参照を保存。コード専用 ID の収録一覧は未接続 | 参照プロパティと実行中の要求は別 | 実測・参照の有無で Pack が変わる | 実測・未参照の登録済み画像も取得可 | 実測・コードだけの画像は欠落 | 一時、前回の音声例 |
| R3 型と参照切れの検出 | Scene・Catalog・Cook に判定が重複 | 参照の選択時に型をチェック | 組み込み Model を許可 | 実測・下表の8種類は全て解析可能 | 起動時・要求時に解決。全8種の実行は未検証 | 実測・組み込みの誤拒否、Scene／Prefab の見逃し、UI の誤診断 | SceneScript、一時 |
| R4 非同期読込・先読み | 同一 ID の読込共有、通常要求を優先、先読みを昇格 | 保留件数を製品向けに指定 | Texture／Material／Model を要求・先読み、状態確認 | 要求自体は保存しない | 実測・同じ画像の先読みと通常要求 | 実測・同じ組み合わせ | 一時、ResourceManager 試験 |
| R5 取消・所有・回収 | 最後の利用者が離れたとき停止を通知。保持キャッシュは予算内で再利用 | CPU キャッシュ容量 | 取消・解放、Scene 所有、型付き先読みの保持 | 実行中の状態 | 実測・先読みだけ取消後、通常要求成功 | 実測・同じ結果。Pack I/O にも停止を通知 | 一時、ScriptRuntime 試験 |
| R6 追加 Scene と Prefab | 依存準備、公開、破棄、同時要求の管理 | 参照を割り当て、製品予算を設定 | `load_scene_async`、`spawn_prefab_async`、アンロード | 定義と参照だけを保存 | 製品の転送予算は使わない。動的 Prefab の差あり | 実測・先読み、予算拒否、所有 Scene の破棄に伴う取消、再読込 | ProductAssets、第4分野 |
| R7 GPU 反映と予算 | CPU の Ready、Copy 完了、描画用世代の切替を区別 | GPU Texture、Upload、バッファ再利用、粒子の上限 | 読込済み Material・Texture を適用。Model の直接適用は未接続 | 製品ごとの設定を保存 | GPU 適用は Script から確認できない | 実測・画像を後から1枚適用。予算管理あり | 一時、ProductAssets |
| R8 差分 Cook・診断 | PNG の変換結果を再利用し、Pack を一時ファイルから置換 | ビルド時に Cook。収録理由を確認する画面は未接続 | 実行時の失敗理由は一部集約 | `Assets.cuepak` と起動設定 | 通常の Play は Pack を作らない | 実測・再 Cook、直接読込、起動 | Cook 試験、一時 |

### Play で読めても製品で欠落する条件

同一の 128×128 PNG を別々の ID で登録した。片方に `includeInPackage=true`、もう片方は通常の `.cuemeta` とした。両方の ID を同一 Script のソースに書き、起動 Scene の画像参照には含めなかった。

| 指定方法 | Play／Debug Play | 製品 Pack を直接読込 | Windows Release での要求 |
|---|---|---|---|
| 画像 A　`includeInPackage=true` | どちらも Ready | BC7、8段 | Ready。通常要求を残し、先読みだけ取り消せた |
| 画像 B　ID をコード内だけで指定 | どちらも Ready | `AssetPack.missing_asset` | Failed |
| 画像 B　別コピーの Scene に `property.probe=asset:<画像BのID>` を追加して再 Cook | プロジェクトから読み込み成功 | 同じ ID で BC7、8段に復元 | 収録だけを比較。追加プロパティでの App 起動は未実施 |

[Play のプロジェクト読込](../../Engine/Source/WindowsHost/Private/ProjectSceneAssets.cpp#L557) は登録済み資産を参照する。製品の [収録処理](../../cmake/CookGameAssets.ps1#L1185) は全 Scene・Prefab とそれらの依存、[保存済み Script の Asset 参照](../../cmake/CookGameAssets.ps1#L1243) などから対象を決める。Script ソース内の文字列は列挙しない。**Pack に収録することと、起動時から GPU に載せることは別**。今回の画像 A も起動時の GPU 常駐枚数は0、実行中に1になった。

制作時は参照を Inspector で割り当てて Scene／Prefab に保存する。画像をコードからだけ呼ぶ場合は `.cuemeta` の明示収録が使える。音源にも [第9分野と同じ問題](M26-02-Physics-Animation-Audio.md#L139) があり、画像のフラグを全種別に流用できるとは限らない。

### 同じ Scene 形式で依存検証を比較

起動 Scene のコピーを v21 にそろえ、共通の `mesh.assetId=cue://engine/mesh/cube` を残し、ケースごとに1種類の参照を追加。8件とも [Scene::load](../../Engine/Source/Scene/Public/Scene/Scene.h#L260) で読込成功。その後 `CookGameAssets.ps1 -PackStartupScene` を個別に実行した。Scene ファイルの解析、登録済み Script のスキーマ検証、Cook は別工程。ここでの異常系はファイルを直接作り、参照先の削除や外部更新を想定した。

| 追加した値 | Cook の実測 | 判定 |
|---|---|---|
| Script の `asset:` が空 | 成功 | 空欄の対照 |
| Script の `asset:` に実在する Marker の ID | 成功 | 通常の Asset の対照 |
| Script の `asset:cue://engine/mesh/cube` | `Script Asset is missing or has the wrong type` | **組み込み Model を誤拒否**。同じ Cube が Mesh 欄だけなら成功 |
| Script の `asset:` に存在しない UUID | 同じエラーで拒否 | 欠落を検出 |
| Script の `scene:` に存在しない UUID | 成功 | 参照先の欠落を検出できない |
| Script の `prefab:` に存在しない UUID | 成功 | 同上 |
| 未登録の Effect ID と `playOnStart=false` | Effect がないと診断し拒否 | 自動再生しない場合も収録には必要 |
| 未登録の `ui.textureAssetId` | `Material is missing or has the wrong type` | 欠落の検出は正しいが、画像を材質と誤表示 |

- [Editor の型判定](../../Engine/Source/EditorHost/Private/EditorHost.cpp#L4781) と [Scene の保存試験](../../Engine/Tests/Scene/SceneScriptTests.cpp#L71) は組み込み Cube を許可する。[Cook の Mesh 処理](../../cmake/CookGameAssets.ps1#L1051) と [Script 用の辞書検索](../../cmake/CookGameAssets.ps1#L1252) で特別扱いが異なる。
- [Script 値の収集](../../cmake/CookGameAssets.ps1#L966) に `scene:` と `prefab:` の存在・型の照合も必要。動的ロードという性質は維持し、起動時の強制読込には含めない。[UI の診断](../../cmake/CookGameAssets.ps1#L1204) は型名を実際の種別から取得する。

### 実行時の責務と上限

- **取得と取消**　[ResourceRequests](../../Engine/Source/Assets/Private/ResourceRequests.cpp#L155) は同一 ID への要求を共有し、最後の利用者が離れると停止を通知する。[Play の画像・モデル読込](../../Engine/Source/WindowsHost/Private/ProjectSceneAssets.cpp#L571) は処理中の停止トークンを使わない。[製品用の読み込み](../../Engine/Source/WindowsHost/Private/ProductSceneAssets.cpp#L64) は [Pack の範囲 I/O](../../Engine/Source/Assets/Private/AssetPack.cpp#L845) まで通知する。取消が受理される時刻と、処理・メモリ利用が終わる時刻は区別する。実 I/O の停止所要時間は未測定。
- **公開 API**　[通常要求と型付きの先読み](../../Engine/Source/Script/Public/Script/Behaviour.h#L478) で保持期間が違う。通常の完了コールバックは [結果を借りる](../../Engine/Source/Script/Private/AsyncRequests.cpp#L305)。型付きの先読みは [Handle の生存中に保持](../../Engine/Source/Script/Private/AsyncRequests.cpp#L328) する。[低水準 API](../../Engine/Source/Script/Public/Script/GameObject.h#L279) では状態、取消、返却を明示できる。[型付き Model](../../Engine/Source/ScriptData/Public/ScriptData/ScriptData.h#L101) は読めるが、既存 Object の Mesh を直接入れ替える標準操作が見当たらない。失敗時は [共通エラー](../../Engine/Source/Script/Private/AsyncRequests.cpp#L248) に集約される箇所があり、欠落・予算・形式を区別しにくい。
- **所有期間**　適用した画像は Object が参照を保持する。動的 Material は [Scene が保持する一覧に追加](../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L314) されるため、別材質に変更しても以前の材質が Scene 解放まで残り得る。[未使用キャッシュ](../../Engine/Source/Assets/Private/RetainedResourceCache.cpp#L205) と実際に参照中のリソースは区別する。多数の差し替えによる実メモリ増加は未検証。
- **製品固有の制約**　[ビルド設定](../../Engine/Source/EditorUi/Private/BuildPanel.cpp#L194) の [既定値](../../Engine/Source/ProjectBuild/Public/ProjectBuild/GameAppSettings.h#L20) は CPU キャッシュ64 MiB、GPU Texture 256 MiB、保留256件。[Scene／Prefab の生存要求枠](../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L19) の256件と [1更新での有効化試行1件](../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L847) は別の制約。[PlayHost](../../Engine/Source/PlayHost/Main.cpp#L453) は [製品向け段階公開](../../Engine/Source/GameHost/Windows/Private/WindowsGame.cpp#L538) を同条件で通さない。独立 Play は [プロジェクトの描画資産](../../Engine/Source/PlayHost/Main.cpp#L658) を先に準備する。
- **再取り込み**　[Asset Browser](../../Engine/Source/EditorUi/Private/AssetBrowser.cpp#L496) と [Importer](../../Engine/Source/ModelImport/Private/ObjImporter.cpp#L1444) は通常の保持と元材質からの更新を分ける。[FBX ノードの変更](../../Engine/Source/ModelImport/Private/ObjImporter.cpp#L2312) には再取り込み時の制約がある。[変換結果の再利用](../../cmake/CookGameAssets.ps1#L1410) と [Pack の置換](../../cmake/CookGameAssets.ps1#L1657) は実装済み。全種別で依存先ごとに差分 Cook し、再処理理由を可視化する機能は見当たらない。

## 対応の優先順位

以下は改修案。今回は対応表と検証記録を作成した。

| 順 | 区分・担当 | 対応案 | 完了を判断するテスト |
|---|---|---|---|
| 1 | 未接続・Play／描画 | M5 の画像 ID と GPU 適用処理を接続。独立 Play も確認 | 同一の画像を適用・解除し、両 Host で材質 ID、適用後の画素、取消時の状態が対応する |
| 2 | 不具合・Scene／Assets／Cook | R3 の組み込み ID、参照先、型名の判定を共通化。既報の Prefab 依存も統合 | 8ケースの結果が制作時と一致し、UI の欠落は Texture と表示。Effect／画像付き Prefab が両方で開く |
| 3 | 不具合・EditorHost／Play | WARP の長い更新と表示応答期限の扱いを調査。停止した子プロセスの検出は維持 | 初回起動と再起動で複合 Scene の Play を完走。子プロセス無応答時は適切に終了 |
| 4 | 不具合・Effect | F3 の全体長を共通化し、未知の入力名を検出する | 遅延あり・なし、シーク、巻き戻し、子イベントを同じ時間軸で評価。入力名の誤りを特定できる |
| 5 | 制作経路の接続・Editor | M2 の新規作成、Base Color 画像の指定・解除、R2 の明示収録と依存一覧を追加 | GUI の操作だけで新規材質を作成・保存・再読込。製品用の収録先と理由を確認できる |
| 6 | API 拡張・Script／Runtime | F5 の定義差し替え・完了通知、M4 の Slot 指定、R7 の Model 適用、失敗理由と GPU 公開状態の照会 | 追加 Scene での差し替えと破棄、同時要求、GPU 予算不足を区別できる |
| 7 | 制作環境の拡張・Assets | Cook 済みプレビュー、依存単位の差分 Cook、未使用 Material の回収と予算表示 | 元画像1枚の更新で影響する資産と処理時間を記録し、連続差し替え時の保持量を確認 |

### 重複と移行

- [#275](M26-01-Module-Boundaries.md) の境界に沿い、定義や依存の解決は Assets／Scene、CPU の所有は ResourceManager、GPU 世代と Fence は Renderer に残す。共通化する対象はタイムライン終端、依存の列挙・型検証、動的画像の適用手順。旧形式の読込や明示的な要求 API は用途があり、今回すぐに削除する対象は特定していない。
- [#280 リフレクション](https://github.com/tochouseito/CueEngine/issues/280) に Effect の入力名、材質の編集項目、参照の型・組み込み ID・収録規則を引き継ぐ。Inspector、保存、Cook の判定をそろえる。
- [#281 CueRuntime](https://github.com/tochouseito/CueEngine/issues/281) に非同期の所有範囲、完了通知の寿命、CPU Ready と GPU 公開の違い、Scene 破棄時の取消を引き継ぐ。型付き先読みと通常要求で保持期間を取り違えない。

## 検証範囲と再現方法

**既存テスト**　Windows x64 の既存 Debug ビルドで CTest **45件成功、失敗・スキップともに0件、432.14秒**。以下は再実行用。追加の一時試験と2本の製品 App は含まない。

~~~powershell
ctest --preset windows-vs2026-debug -j 1 --output-on-failure -R '^Cue\.(Runtime\.(World|GameSession|GameStartup)|Scene\.(RenderComponents|Core|Instantiation|Prefab|PrefabPack|FileLoading|Script)|Effect\..*|Assets\..*|Platform\.Windows\.(AsyncFile|FileSystem)|Editor\.(Script|ScriptUi|AssetBrowser|Document|Ui|Application|EmbeddedPlay|EffectPlay)|Script\.(Runtime|Sdk)|Renderer\.(SceneExtraction|DX12\.(EffectParticles|AlphaMask|SceneRenderer|FilterMesh|MeshPool))|GameRuntime\.SceneStreaming|WindowsHost\.(TextureCache|ProductSceneAssets|StartupContent))$'
~~~

- 第10分野は [階層と入力](../../Engine/Tests/Scene/EffectEditorTests.cpp#L22)、[モジュールと定義](../../Engine/Tests/Scene/EffectModuleTests.cpp#L185)、[Editor 操作](../../Engine/Tests/Editor/EditorUiTests.cpp#L735)、[配置の保存](../../Engine/Tests/Scene/SceneRenderComponentsTests.cpp#L766)、[GameSession](../../Engine/Tests/Runtime/GameSessionTests.cpp#L379)、[粒子の履歴と描画](../../Engine/Tests/Renderer/DX12SceneRendererTests.cpp#L1309)。
- 第11分野は [材質と画像](../../Engine/Tests/Assets/AssetCatalogTests.cpp#L1258)、[Editor 操作](../../Engine/Tests/Editor/EditorApplicationTests.cpp#L568)、[マスク](../../Engine/Tests/Renderer/DX12SceneRendererTests.cpp#L1165)、[複合材質](../../Engine/Tests/Renderer/DX12SceneRendererTests.cpp#L5458)、[型付き API](../../Engine/Tests/Script/ScriptSdkTests.cpp#L803)。
- 第12分野は [OBJ](../../Engine/Tests/Assets/ObjImporterTests.cpp#L315)、[FBX の再取り込み](../../Engine/Tests/Assets/ObjImporterTests.cpp#L418)、[GLB の編集保持と失敗時の復元](../../Engine/Tests/Assets/GlbImporterTests.cpp#L383)、[要求共有・取消](../../Engine/Tests/Assets/ResourceManagerTests.cpp#L548)、[優先度とキャッシュ](../../Engine/Tests/Assets/ResourceManagerTests.cpp#L781)、[追加 Scene](../../Engine/Tests/GameRuntime/SceneStreamingTests.cpp#L109)。

**追加試験 A　Editor から製品まで**

1. [RotateCube 統合試験](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.ps1#L39) と同じ方法で一時プロジェクトを新規作成。起動 Scene を v17 とし、Cube に Marker と ArcBeam を設定。自動再生は無効。画像 A／B は第12分野の条件とし、元画像は同一。検証用の初期値はファイルで準備した。
2. [EditorHost 試験](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.cpp#L311) の一時コピーに [受信 Snapshot](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.cpp#L293) の記録を追加。EditorApplication で X を 0 → 0.25 に編集して保存。実 GPU で再読込、Play、Debug Play、停止後の編集姿勢の維持、[Release ビルド](../../Engine/Tests/EditorHost/RotateCubeIntegrationTests.cpp#L632) を確認した。
3. Script の開始時に Effect を再生・一時停止し、0.25秒へシーク、Seed 123、速度0.5倍で再開。入力名 `Powre` と `Power` を時間をずらして指定。同じ画像 A を先読み・通常要求し、先読みだけ取り消す。通常要求の Ready 後に材質、色、画像を設定し、要求を解放する。別の画像 B は同じ Script で結果だけを記録した。
4. 同じゲームを Windows x64 Release、実 GPU で `--frames 120 --validation-report <出力先> --validation-image <出力先>` により実行。1,280×720 の最終画像を取得。静的登録、150更新・120描画、`textureOverrideFrames=118`、画像予算拒否0、正常終了。`AssetPack::read_effect` で ArcBeam の8ノードがプロジェクトの定義と一致し、Marker も取得成功。読み込みと描画側の適用を別々に検証した。

**WARP での差**　追加試験 A を WARP にすると、通常 Play が Running になった後、回転確認の途中で3回とも Failed へ移った。3回目は一時コピーに計測だけを加えた。表示要求を出した `EditorHost::step()` が **43,766 ms** 続き、[表示応答期限15,000 ms](../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L50) を超え、次の [poll](../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L1915) で `Play.view_timeout` になった。ゲーム側の画像・材質の適用要求と `Power` 設定は完了済み。失敗条件は特定できたが、長い step の内訳や特定の機能単独での発生条件は未特定。個別の WARP 描画試験と実 GPU での同じ統合試験は通った。WARP での Debug Play には到達していない。

**追加試験 B　製品での非同期読み込みと異常系**

[ProductAssets 用の試験](../../Engine/Tests/GameRuntime/ProductAssetIntegrationTests.ps1#L53) で別の一時プロジェクトを生成。専用ビルドディレクトリで `Cue.GameAppPackage` を Windows x64 Release でビルドし、`-AppDirectory <App> -UseHardware` を実行した。

- [120フレームの実行](../../Engine/Tests/GameRuntime/ProductAssetIntegrationTests.ps1#L247) に成功。GPU 画像予算1 MiB、ピーク786,432 B、常駐画像1 → 2 → 1枚、Mesh のピーク2・終了時1、回収2区画、予算拒否1回。[先読み、所有 Scene の破棄に伴う取消、再要求](../../Engine/Tests/GameRuntime/ProductAssetFixture.cpp#L46) が完了した。
- [コピーした Pack での故障試験](../../Engine/Tests/GameRuntime/ProductAssetIntegrationTests.ps1#L293) は、依存欠落で `AssetPack.missing_dependency`、型違いで `AssetPack.dependency_type`、DDS 末尾1バイト欠落で `TextureDds.mips` を返し、いずれも対象 ID 付きで起動を拒否した。

**未検証**　Editor を手で操作して全パネルを巡る試験、独立ウィンドウ Play、同一 Tick の実 GPU 画素比較、全描画形状・全 PBR マップの製品比較、長時間連続切り替え、異なる GPU での再現。主比較は EditorHost の受信データ、ゲーム側の要求結果、製品の描画公開回数に限る。標準の Sample に今回の画像比較用 Script は含まれない。リポジトリのエンジンコード・サンプル・テスト定義は変更していない。
