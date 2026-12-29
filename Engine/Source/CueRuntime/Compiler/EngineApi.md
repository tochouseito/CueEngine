# C# から使える Engine API

[Behaviour の型宣言](Contract.cs) と [追加 API の宣言](Contract.EngineApi.cs) が型検査の対象になる。
呼出先は [変換規則](Compiler.EngineApi.cs) と [SDK の補助処理](../../Script/Public/Script/EngineApi.h) を参照。
引数は位置順に指定する。戻り値のない API が失敗した場合と、取得を必須にした API で対象がない場合は
Script の診断に元のエラーが渡る。例外をゲーム側で捕捉する前提にせず、任意の参照は利用前に検査する。

## オブジェクトとコンポーネント

| C# | SDK | 所有と失敗時の扱い |
|---|---|---|
| `Self()`、`Resolve(ObjectRef)`、`FindById`、`FindByName` | `GameObject::handle/find_by_id/find_by_name` | 呼出元 Scene 内を検索する。対象なし、名前の重複は無効な GameObject。別 Scene の検索は先頭引数に Ready の SceneRequest を指定する |
| `IsAlive`、`SameObject`、`Exists`、`RequireObject`、`IsOther` | `GameObject::resolve`、`Behaviour::find_object/same_other` | World・Index・世代で照合。SameObject は同じハンドルかだけを判定し、生存判定は IsAlive で行う。RequireObject は ObjectRef が必須のときに使う |
| `CreateObject(id,name)`、`Destroy`、`IsActive`、`SetActive` | `GameObject::create_object/destroy/is_active/set_active` | 新規作成は呼出元と同じ Scene に予約し、構造変更の確定後に検索できる。ID はその Scene 内で一意にする。破棄予約後は同じ更新中でも無効になる。Active と生存は別判定 |
| `GetParent`、`SetParent`、`ClearParent`、`WorldPosition`、`SetPosition`、`SetScale` | `parent/set_parent/world_transform/transform/set_transform` | 親がなければ無効ハンドル。親子変更は確定後に反映する。位置とスケールの設定値はローカル座標 |
| `GetComponent<T>`、`TryGetComponent<T>` | `GameObject::get_component<T>` | 現時点の値を複写する。Try は未装着・失効時に Found が false。未取得の Value はエラー |
| `AddComponent<T>`、`RemoveComponent<T>` | `GameObject::change_component<T>` | 構造変更を予約する。確定時に破棄済みの対象へ適用しない |
| `GetScript<T>(ObjectRef または GameObject, instanceId)` | `ScriptHandle<T>::invoke`、`GameObject::with_script` | 公開メソッド呼出時に対象を再確認。同型が複数ある場合は割当 ID が必要 |

対象 T は TransformComponent（Position、Scale）、CameraComponent（VerticalFovRadians、NearClip、FarClip）、
MeshRendererComponent（AssetId）。GameObject、ComponentResult、各種要求は実行中だけ保持し、
Inspector や Scene に永続化する参照には ObjectRef、SceneRef、PrefabRef などを使う。

## ゲーム機能の対応表

| 分野 | C# | SDK と結果の扱い |
|---|---|---|
| 物理・接触 | AddForce、AddImpulse、Raycast、SphereCast、CapsuleCast、OverlapBox、ObjectAt、OnCollision 系、OnTrigger 系 | `Behaviour::add_force/add_impulse/raycast/sphere_cast/capsule_cast/overlap_box`。Hit は HasHit の後に Object、Position、Normal、Distance を読む。複数結果は Count と添字で取得 |
| 移動 | NavigateTo、StopNavigation、NavigationStatus、HasArrived、IsUnreachable | `navigate_to/stop_navigation/navigation_status`。到着と到達不能を区別する |
| Camera | GetMainCamera、SetMainCamera、TrySetMainCamera、ClearMainCamera、SetCamera | `GameObject::main_camera/set_main_camera/set_camera`。画角は垂直方向のラジアン。名前で見つからないとき Try は変更しない |
| 描画 | SetBaseColor、ClearBaseColor、SetMaterial、ClearMaterial、SetPointLight、SetDirectionalLight、SetSpotLight、SetLine | `GameObject::set_base_color/set_material`、光源・線の設定。色は線形 RGB とアルファ。スポット半角は度 |
| モデル・材質の差替え | ReplaceModel、ModelStatus、CancelModelChange、SetMaterialSlot、ClearMaterialSlot、MaterialSlotStatus、CancelMaterialSlotChange | モデル・スロット別の変更要求。1 読込、2 CPU 準備完了、3 転送待ち、4 描画反映、5 失敗、6 取消 |
| 音声 | PlaySound、PlayAudioSource、StopAudioSource、SetAudioSourceVolume、SetMasterVolume、SetBgmVolume、SetSfxVolume | `play_sound/play_audio_source/stop_audio_source/set_audio_source_volume/set_audio_volume`。任意の AudioRef は Id が空なら再生しない |
| アニメーション | PlayAnimation、SetAnimationPlaying、SeekAnimation、SetAnimationSpeed、SetAnimationFloat/Int/Bool/Trigger、ResetAnimationTrigger | `play_animation/set_animation_playing/seek_animation` と Controller 入力。Clip 番号は 0～65535、時間は秒。入力名・型は Controller の定義に合わせる |
| Effect | PlayEffect、StopEffect、PauseEffect、ResumeEffect、ReplaceEffect、CancelEffectChange、SeekEffect、SetEffectSpeed、SetEffectSeed、SetEffectParameter、ClearEffectParameter | `Behaviour` の Effect 操作。OnEffectEvent は完了、停止、差替え、Scene 破棄、取消、失敗、再開を区別する |
| Scene・Prefab | SceneRef.Id、SceneById、LoadScene、SpawnPrefab、SceneStatus、CancelSceneLoad、UnloadScene、UnloadCurrentScene | `load_scene/spawn_prefab/scene_status`。要求ごとに Loading、Ready、Failed、Cancelled を確認。公開前に取消し、Ready 後はアンロードを予約する。SceneById は ID を格納するだけで存在確認は読込時 |
| Asset | RequestAsset、PrefetchAsset、AssetStatus、CancelAsset、ReleaseAsset | `GameObject::request_asset/prefetch_asset/asset_status/cancel_asset/release_asset`。ModelRef と MaterialRef を受け付ける。状態は SceneLoadState と共通。利用終了後に解放し、失効後は使わない |
| UI | Label、Button、Bar、UiLine、UiValue、UiPressed、SetUiText、SetUiValue | `ui_label/ui_button/ui_bar` は正規化矩形で提出。UiLine は改行を空白に変え、3 以上の指定バイト数に収める。ObjectRef の UI 値は UiPressed が 0.5 以上で true |
| UI 装飾 | UiRect、UiRectOutline、UiDrawLine、UiPolygon、UiImage、UiNineSlice | 画面に重ねる入力判定のない図形と画像。下の「画面上の装飾とスタイル」を参照 |
| 表 | HasRow、GetRow | `open_table().find/get`。行名が任意なら HasRow を先に使う。ItemRow は NameKey、Price、Attack、EnemyRow は NameKey、Hp、Attack、AttackIntervalMs、ItemNameRow は Ja、En（省略時は空文字） |
| 表示・時刻・診断 | DisplayWidth、DisplayHeight、MaxFps、VSync、SetDisplay、DeltaTime、DeltaNanoseconds、UpdateTick、Report | `display_settings/set_display_settings/delta_time/update_tick/report`。秒とナノ秒を区別する。VSync 有効時は Tearing を無効化。Report は重大度とメッセージを渡す |

## 画面上の装飾とスタイル

`Update()` で表示するたびに提出する。矩形は左上の X、Y、幅、高さ、線は始点と終点を
Game View の左上からの割合で指定する。画面をまたぐ装飾は表示領域でクリップする。
線幅、角丸、文字の左右余白には 16:9 の 960×540 を基準にした論理画素を使う。
例えば太さ 2 の線はフル HD で 4 画素、4K で 8 画素に相当する。

| C# | NativeBase | 描画内容 |
|---|---|---|
| `UiRect(x, y, w, h, color, layer)` | `ui_rect(rect, color, layer)` | 塗りつぶし矩形 |
| `UiRectOutline(x, y, w, h, color, thickness, layer)` | `ui_rect_outline(rect, color, thickness, layer)` | 内側へ太さを取る中空の枠 |
| `UiDrawLine(start, end, color, thickness, layer)` | `ui_draw_line(start, end, color, thickness, layer)` | 2 点を結ぶ線分。長さ 0 は描かない |
| `UiPolygon(points, color, thickness, layer)` | `ui_polygon(points, color, thickness, layer)` | 凹形にも対応する閉じた多角形。幅 0 は塗りつぶし、正の幅は輪郭 |
| `UiImage(x, y, w, h, texture, color, degrees, pivot, layer)` | `ui_image(rect, texture, color, degrees, pivot, layer)` | 透過画像の色とアルファを乗算し、指定した点の周りで回転 |
| `UiNineSlice(x, y, w, h, texture, left, top, right, bottom, color, layer)` | `ui_nine_slice(rect, texture, left, top, right, bottom, color, layer)` | 四隅を保ち、辺は一方向、中央は二方向に伸縮 |

Scene の画像、Script の装飾（動的画像を含む）、部品の順で重ねる。装飾同士は省略時 0 の `layer` が大きいほど手前で、同じ値なら後から提出したものが手前になる。
装飾は入力を消費せず、64 件の部品枠と独立して 1 Tick に合計 4,096 件まで提出できる。超過や無効な値は Script エラーになる。
正規化した RGBA の各成分は 0〜1 で、アルファを省略すると 1 になる。色へのアルファ乗算は Shader が行う。

- 多角形は `Float2[]`（NativeBase は `std::span<const cue::math::float2>`）で外周を 3〜64 点指定する。始点の再掲、自己交差、折り返しは不可。配列を使い回しても、描画には提出時の頂点が残る。
- 画像は Inspector で 2D テクスチャを割り当てた `TextureRef` で参照する。未割り当てと GPU 転送待ちは非表示。色の既定は白、不透明度は 1。回転は時計回りの度数で既定は 0、支点は画像左上が (0, 0)、右下が (1, 1)、既定は中央。
- NineSlice の左・上・右・下は元画像の画素数で指定する。各辺は同じ数の論理画素を占め、向かい合う辺の合計が表示幅や高さを超えると比率を保って縮む。中央が透明な画像は下の描画が透ける。

```csharp
var accent = new UIColor(0.2f, 0.85f, 1.0f);
var panel = new UIColor(0.02f, 0.06f, 0.1f, 0.75f);
var style = new UIStyle(panel, new UIColor(1, 1, 1), accent, accent, 2, 6, 8, 1);
UiRect(0.05f, 0.05f, 0.3f, 0.15f, panel);
UiRectOutline(0.05f, 0.05f, 0.3f, 0.15f, accent, 2);
UiDrawLine(new Float2(0.4f, 0.5f), new Float2(0.46f, 0.5f), accent, 2, 1u);
Label(0.06f, 0.06f, 0.28f, 0.07f, "シールド", style);
Bar(0.06f, 0.14f, 0.28f, 0.04f, 0.75f, style);
```

`UIStyle` の引数は背景色、文字色、枠色、進捗とホバーの色、枠幅、角丸半径、文字の左右余白、部品全体の不透明度の順。
最後の 4 項目の既定値は 0、0、8、1。`Label`・`Button`・`Bar` の最後に渡す。
指定がないときは従来の描画を維持する。スタイルが違ってもボタンの判定は従来の矩形のままとする。
多角形と動的画像は Script ABI 31 から利用できる。Editor と PlayHost は同じ通信版を使い、製品用 Shader を再 Cook する。
画像と多角形を重ねる例は [GameUI の Hud.cs](../../../../Samples/GameUI/Source/Hud.cs) を参照。

## マテリアルの動的パラメーター

Script ABI 32 と Play 通信版 34 で追加。Editor と PlayHost をそろえ、ゲームスクリプトを再ビルドする。
Material Graph の出力につながった `Parameter` に名前で値を設定する。同じ材質を参照するほかのオブジェクトとスロットには影響しない。

```csharp
var panel = Self();
SetMaterialFloat(panel, 0, "SweepPosition", 0.75f);
SetMaterialColor(panel, 0, "GlowColor", new Float3(0.0f, 0.9f, 1.0f), 1.0f);
SetMaterialFloat(panel, 0, "GlowIntensity", 3.0f);
// 発光を終えるときに強度だけを保存値へ戻す
ClearMaterialParameter(panel, 0, "GlowIntensity");
```

- スロット番号はモデルのマテリアル一覧で 0 から数える。組み込み Cube とスロットを持たない旧モデルは 0 を使う。
- `SetMaterialFloat` は 1 成分。`SetMaterialVector` は `Float2`、`Float3`、または `Float3` と第 4 成分を受け取る。
- `SetMaterialColor` は線形 RGB の `Float3`、または線形 RGBA の `Float3` とアルファを受け取る。色もベクトルもグラフの成分数に合わせる。第 4 成分はグラフ内の値で、透明度を自動では変更しない。
- NativeBase では `GameObjectRef` の `set_material_float`、`set_material_vector`、`set_material_color`（RGBA）、`clear_material_parameter` を使う。`GameObject` で直接呼ぶ場合は `Result<void>` を確認する。
- 存在しないスロット、名前、成分数違い、非有限値はエラーになり、直前の値を保持する。解除は保存済みのインスタンス値、指定がなければノード既定値に戻す。
- `SetBaseColor` は従来どおりグラフの Base Color 出力より優先される。Emission は独立して評価される。レイトレーシングの二次光線では従来の固定材質が使われる。

[動作サンプル](../../../../Samples/MaterialParameters/Source/Glow.cs) では 2 枚の板の片方にだけ適用する。

## 保存と読込

保存先は `GameSession` の Project ID と用途で分かれる。製品は `CueSaves`、Play は `CuePlaySaves`、
検証実行は `CueValidationSaves` の下に `<Project ID>/<slot>.cuesave` を作る。スロット番号は uint。
ゲームから任意のファイルパスは指定しない。

| 操作 | SDK と結果 |
|---|---|
| ListSaveSlots、SlotAt | `list_save_slots` が返した番号順のスナップショット。Count 件から選択し、範囲外の添字はエラー |
| HasSave、LoadText、LoadBytes | `load_slot`。未保存時は空文字または長さ 0。保存済み空データと区別する場合は HasSave を使う。LoadText は NUL や不正な UTF-8 を拒否 |
| SaveText、SaveBytes | `save_slot`。文字列は UTF-8、終端 NUL なし。置換が公開されたら true、通常の書込失敗は false。致命的な失敗は診断になる |
| SaveTextWithResult、SaveBytesWithResult | 同じ 1 回の書込で SaveOutcome を返す。Published は公開成功、DurabilityConfirmed は電源断への耐性も確認されたかを示す。公開成功時に後者が false でも、再試行で同じ報酬を二度加算しない |
| RemoveSave | `remove_slot`。削除したら true、未保存なら false |
| EmptySave、AppendByte、AppendInt、AppendFloat | SaveData は所有値。追加後の値を返し、元の値を変えない。Byte は 0～255、Int と Float は 4 バイトのリトルエンディアン。既定上限 64 MiB |
| ReadByte、ReadInt、ReadFloat | 先頭からのバイト位置で読む。Length を確認し、未知の形式や短いデータは読み出す前に拒否する |
| TextRecord.Count、Field、Number、IsKey、IsId | [行形式の検査](../../Script/Public/Script/TextRecord.h)。末尾 LF の 1 行を空白で区切る。壊れた行は Count が 0、範囲外は Field が空、数値の変換失敗は Number が指定した代替値を返す |
| LaunchFlag | 英大文字と数字、アンダースコアからなる末尾 `_EXHIBITION` の起動フラグを確認する。値が 1 の場合に限り true。環境変数の内容は返さない |

```csharp
var data = AppendInt(AppendByte(EmptySave(), 1), gold);
if (!SaveBytes(5u, data)) Report(1u, "保存先への反映を確認できませんでした。");
var saved = LoadBytes(5u);
if (saved.Length == 5 && ReadByte(saved, 0) == 1) gold = ReadInt(saved, 1);
```

[生成試験](Tests/VerifyEngineApi.ps1) は不正な型・引数の拒否と以前の生成物の保全も確認する。
CTest の `Cue.Script.EngineApi` は [共通の 5 更新](../../../Tests/Script/EngineApiProbe.cs) を Play 用・製品用に分けた
GameSession で実行する。[EngineApiSurface.cs](../../../Tests/Script/EngineApiSurface.cs) は
アセットや物理シーンが必要な呼び出しの型と C++ の接続をビルド時に確認する。
