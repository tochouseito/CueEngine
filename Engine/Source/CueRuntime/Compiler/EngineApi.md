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
MeshRendererComponent（AssetId）、読み取り専用の SplineComponent（Length、IsClosed）。GameObject、ComponentResult、各種要求は実行中だけ保持し、
Inspector や Scene に永続化する参照には ObjectRef、SceneRef、PrefabRef などを使う。

### Scene の Timeline

Script ABI 40 で追加。呼出元が所属する Scene の Timeline ID を指定します。
表示名は重複できるため、保存した UUID を使います。下の例では [Scene の記述例](../../../Documents/M31Timeline.md)
にある距離基準の演出を再生します。

```csharp
protected override void Start()
{
    PlayTimeline("33200000-0000-4000-8000-000000000004", true, 1.0);
}

protected override void Update()
{
    var route = "33200000-0000-4000-8000-000000000004";
    var state = GetTimelineInfo(route);
    if (state.IsPlaying && state.IsDistance)
    {
        // 例では毎回 0.25 進める。経路に沿って移動するときはその Tick の走行距離を渡す
        AdvanceTimelineDistance(route, 0.25);
    }
}
```

- `PlayTimeline(id)` は等速で 1 回再生します。`PlayTimeline(id, loop, speed)` は周回と倍率も指定できます。
- `PauseTimeline(id)` と `ResumeTimeline(id)` は位置を保ちます。`StopTimeline(id)` は先頭に戻します。
- `SetTimelineSpeed(id, speed)` は負の倍率で逆再生できます。`SeekTimeline(id, position)` は発音や生成を繰り返さずに移動します。
- 秒基準の演出は自動で進みます。距離基準には `AdvanceTimelineDistance(id, distance)` で非負の差分を渡します。
- `GetTimelineInfo(id)` は Position、Length、Speed、IsPlaying、IsPaused、IsFinished、Loop、IsDistance、
  TriggerCount（直前の更新または操作で発生した単発数）、ActiveCount（有効な区間数）を返します。
  取得した値は自動更新されません。該当する ID がない場合や範囲外のシークは Script の診断に記録されます。

#### 演出イベントの受け取り

Script ABI 41 では、同じ Scene 実体で有効な Script に、更新後に発生順で通知します。
同じファイルから別に読み込んだ Scene には届きません。対象が未指定なら `TargetId` は空文字列です。

```csharp
protected override void OnTimelineEvent(TimelineEvent notice)
{
    if (notice.Kind == TimelineEventKind.Signal && notice.Action == TimelineAction.Trigger &&
        notice.EventId == "33200000-0000-4000-8000-000000000008")
    {
        Report(0u, notice.Name);
    }
}
```

- `TimelineId`、`TrackId`、`EventId`、`TargetId` は Scene に記録された ID です。
  `Name` にイベント名、`Position` に通知位置が秒または距離で入ります。
- `TimelineEventKind` は Signal、SpawnPrefab、Camera、Audio、Effect を区別します。
  通知は演出の境界を表すため、非同期の準備完了は保証しません。
- `TimelineAction` の Trigger は単発、Enter と Leave は区間の開始と終了です。
  シークや逆再生で有効になった区間には Restore が届きます。ここで単発処理を重ねないでください。

### Prefab の事前生成と貸出

Script ABI 39 から利用できます。[PrefabPool サンプル](../../../../Samples/PrefabPool/README.md)では、
Inspector の Prefab 参照と整数の Property を使って、Scene ごとに容量を調整します。
永続化するのは参照 ID と容量だけです。`ObjectPool` と `GameObject` は実行中の参照です。

```csharp
[Property("bullet", "Bullet")] private PrefabRef bullet;
[Property("initial", "Initial", 0, 256)] private int initial = 8;
[Property("growth", "Growth", 0, 256)] private int growth = 4;
[Property("maximum", "Maximum", 1, 256)] private int maximum = 32;
private ObjectPool pool;

protected override void Start()
{
    pool = PreparePool(bullet, initial, growth, maximum);
}

protected override void Update()
{
    if (PoolStatus(pool) == SceneLoadState.Ready)
    {
        var instance = TryAcquire(pool);
        if (IsAlive(instance))
        {
            SetPosition(instance, new Float3(0f, 1f, 0f));
        }
    }
}
```

- `PreparePool` は呼び出した Scene Instance に所有されます。ルートは 1 個、子の数は任意です。
  初期数は 0 以上で上限以下、上限は正の整数です。増設数 0 は初期数と上限が同じ場合に使えます。
- `PoolStatus` は Loading、Ready、Failed、Cancelled を返します。Ready は準備完了を示します。
  `GetPoolInfo(pool)` の Capacity、Available、InUse、Pending、MaxCapacity で個体数を確認できます。
- `TryAcquire` はルートを返します。空きがないときは `IsAlive` が false になるため、次の更新以降に再試行します。
  増設できるときは次の更新境界で返却枠を優先し、足りない分を増設単位で用意します。
  増設に失敗した場合は Failed で通知し、既存の貸出は維持します。再度の取得要求または返却で回復できます。
- `ReturnToPool(target)` は子から呼んだ場合も個体全体を返します。通常の Object や古い世代では false を返します。
  返却すると古い参照は即座に失効します。再貸出時の Script は次の更新で初期状態から開始します。
- `DisposePool(pool)` は読込途中でも取り消せます。公開済みの個体は次の更新境界で回収します。
  明示的に破棄しなくても所有 Scene を閉じると解放されます。

### メインカメラを指定時間で切り替える

Script ABI 36 から、切り替え時間を秒単位で指定できる。スクリプトを再ビルドして利用する。

```csharp
// Start やイベントなど、切り替えたい瞬間に一度呼ぶ
SetMainCamera("PlayerCamera");          // 即時
SetMainCamera("OverviewCamera", 0.75);  // 0.75 秒で切り替える
```

- `SetMainCamera(秒数)` は自分、`SetMainCamera(target, 秒数)` は GameObject を指定する。
  `TrySetMainCamera("名前", 秒数)` は対象が見つからなければ現在の遷移を保つ。
- 初回・秒数省略・0 秒は即時。負数や非有限値はエラーになる。繰り返し呼ぶとその都度、現在の視点から再開する。
- `GetMainCamera()` は指定直後から切り替え先を返す。描画・照準・自動 Listener は補間中の視点を使う。
  切り替え時の視点を始点として、移動する終点へ位置・縦画角・Near・Far を線形補間し、回転を球面補間する。
  進行は World の更新時間に従う。カメラ本体の Transform や画角は書き換えない。
- 元のカメラを破棄しても遷移は続く。切り替え先の破棄・無効化や `ClearMainCamera()` では未選択に戻る。

### カメラシェイクを再生・停止する

Script ABI 37 から利用できる。スクリプトを再ビルドし、被弾や爆発が発生したときに一度だけ呼ぶ。
毎フレーム呼ぶと、その都度、新しい揺れが重なる。以下はメインカメラを選択済みで、
Input Manager に `Hit` と `Cancel` を登録した場合の例。

```csharp
// 再生 ID を保持する。停止する必要がなければ戻り値は捨ててよい
private int hitShake;

protected override void Update()
{
    if (Input.ButtonPressed("Hit"))
    {
        hitShake = PlayCameraShake(new Float3(0.08f, 0.04f, 0f),
                                   new Float3(1f, 0f, 2f), 10.0, 0.3, 2.0);
    }
    if (Input.ButtonPressed("Cancel"))
    {
        StopCameraShake(hitShake);
    }
}
```

- 引数はカメラのローカル XYZ 移動振幅、XYZ 回転振幅（度）、周波数（Hz）、継続秒数、減衰指数の順。
  値はすべて有限とし、周波数と継続秒数は正、減衰指数は 0 以上にする。
- 振幅に `(1 - 経過秒数 / 継続秒数) ^ 減衰指数` を掛ける。省略時は 1 で線形に減衰し、
  0 は最後まで一定、2 は早めに弱くなる。X は余弦、Y は正弦、Z は位相を 45 度進めた余弦を使う。
- 複数の揺れは移動量と回転角をそれぞれ加算し、追従・ブレンド後の視点に一度だけ適用する。
  描画、`ScreenPointToRay`、`WorldToScreenPoint` は共通の視点を使う。同じ Tick でシェイクを開始・停止するときは
  その後に照準やマーカーを計算する。保存用 Transform・レンズ・音声 Listener には揺れを加えない。
- 再生 ID はその World だけで有効。カメラ未選択時の戻り値は 0。終了済みの ID と 0 の停止は何もしない。
  `StopAllCameraShakes()` は他の発生元も含めて止める。個々のイベントの取り消しには `StopCameraShake(id)` を使う。
- ブレンド中に始めた揺れはブレンド完了後も続く。メインカメラを再選択・解除・破棄すると以前の揺れは消え、
  新しいブレンドの始点にも残らない。スクリプト自体の無効化で止めたい場合は `OnDisable` で ID を指定して止める。

### ゲームカメラで照準と目標位置を変換する

Script ABI 35 から利用できる。ゲームスクリプトを再ビルドする。
`SetMainCamera` で選択した World のカメラを使う。Scene View のカメラや最初に見つかったカメラは使用しない。
カメラ未選択・無効化・描画領域なしの場合はどちらも `IsValid == false` を返す。

- `Input.Pointer()` と画面座標は、余白を除くゲーム画像の左上が (0, 0)、右下が (1, 1)。右が +X、下が +Y の正規化座標。
  ピクセルへの換算や Y 反転は不要。右端と下端は入力範囲に含まない。余白や非捕捉時には `Input.HasPointer()` で処理を止める。
- `ScreenPointToRay(Float2)` の戻り値は `CameraRay`。Origin は World 空間のカメラ位置、Direction は単位方向。
  範囲外の有限座標も、方向を計算できる場合は画面端で切らず延長する。
- `WorldToScreenPoint(Float3)` の戻り値は `ScreenPoint`。Position は画面座標、Depth は前方軸に沿う World 単位の符号付き距離。
  カメラの背後や視点と同じ深度は無効。前方の画面外や Near／Far の範囲外は有効で、IsInFrustum が false になる。
  IsInFrustum は他の物体による遮蔽を判定しない。

`Update()` でポインターから物理レイを飛ばし、命中した位置に枠を表示する例。

```csharp
if (Input.HasPointer())
{
    var ray = ScreenPointToRay(Input.Pointer());
    if (ray.IsValid)
    {
        var hit = Raycast(ray.Origin, ray.Direction, 1000f);
        if (hit.HasHit)
        {
            var point = WorldToScreenPoint(hit.Position);
            if (point.IsInFrustum)
            {
                var uv = point.Position;
                UiRectOutline(uv.X - 0.01f, uv.Y - 0.015f, 0.02f, 0.03f, new UIColor(0.2f, 0.85f, 1f), 1f);
            }
        }
    }
}
```

表示比はゲームの描画領域から求め、Game View の拡大率や 3D 内部解像度、時間方向のジッターを含めない。
カメラと祖先の Local 変更や画角変更は同じ更新内で反映する。親子の付け替えは構造変更が確定してから反映する。

### Spline の読み取り

`GetComponent<SplineComponent>(path)` で全長と閉路設定を、`SampleSpline(path, distance)` で位置と単位接線を取得する。
距離・位置・接線は最後に同期した World 空間の値。同じ Prefab の別配置は `FindByName(ticket, "Rail")` などで配置ごとに取得する。
移動・拡縮を反映するには同期後に取り直す。制御点や距離表への参照はスクリプトに渡さない。

```csharp
var path = FindByName("Rail");
var rail = TryGetComponent<SplineComponent>(path);
if (rail.Found)
{
    var halfway = SampleSpline(path, rail.Value.Length * 0.5);
    var position = halfway.Position;
    var forward = halfway.Tangent;
    var closed = rail.Value.IsClosed;
}
```

開路は両端に制限し、閉路は負の距離でも周回する。接線は経路の順方向で、方向が定まらないときはゼロになる。
全長ゼロなら始点を返す。未装着・アンロード済みは `TryGetComponent` の `Found` が false。
必須取得やサンプル取得の失敗、NaN・無限大の距離は Script エラーになる。

Scene v27 と Prefab v20 では対象 Object に `spline.path` を 1 行で記録する。
先頭は `open` または `closed`。各点は始点の補間方法（`linear`、`hermite`、`bezier`）、Local 位置 XYZ、
入接線 XYZ、出接線 XYZ の順。点は 2 個以上とし、閉路の先頭は末尾に複製しない。
Hermite は微分値、Bézier は位置に対し入側で引き出側で足すハンドルのベクトルを使う。

```ini
spline.path=open|hermite,0,0,0,0,0,0,0,12,0|linear,4,0,0,0,-12,0,0,0,0
```

### 区間速度とマーカー

Inspector の Spline で始点を選び、次の区間の速度を正の m/s で入力する。
「閉路」は末尾から始点への区間を作る。「ループ」は再生を繰り返す。開路で繰り返すと終点から始点へ瞬時に戻る。
Scene View のギズモを表示し、Inspector の移動プレビューで再生・一時停止・停止・シークすると、緑のリングが経路に沿って移動する。
「マーカーを追加」はプレビューの現在位置を記録する。名前と始点からの距離を入力し Enter で確定する。
マーカー名は経路内で一意な UTF-8 の 1〜255 バイトで、前後の空白、制御文字、`|` は使えない。
World 全長を超えるマーカーは残るが、範囲内に戻るまで通過数は 0 になる。

スクリプトで移動を制御する場合は対象ごとに経過秒数を管理する。次の例では `elapsed` を double のフィールドに保持し、
`paused` の間は時計を進めない。`path` は経路を持つ別オブジェクトで、移動対象には親がないものとする。

```csharp
var next = paused ? elapsed : elapsed + DeltaTime;
var move = TravelSpline(path, elapsed, next, "Gate");
SetPosition(Self(), move.Position);
if (move.MarkerCrossings > 0)
{
    Report(0, "Gate");
}
elapsed = next;
```

`TravelSpline` は 0 以上の有限な累積秒数を昇順で受け取る。同じ時間を渡せば停止する。
位置と接線は World 空間の `Position`、`Tangent` で取得する。`Duration` と `Length` は 1 周分の秒数と距離。
`Loop` が無効なら終点で `IsFinished` が true になる。全長 0 では周回せず始点で終了する。
`StartDistance` から `Distance` の移動中に始点へ戻った回数が `Loops`。
`MarkerCrossings` は開始点を除き到達点を含めた通過回数で、距離 0 は周回時だけ数える。
マーカー名を省略した場合は 0、未登録の名前は Script エラーになる。

保存時は必要な経路にだけ次の設定を追加する。先頭は `once` または `loop`、速度は末尾を含む各制御点の順、
続くマーカーは距離と名前の組。省略時は速度 1 m/s、ループなし、マーカーなし。

```ini
spline.path=closed|linear,0,0,0,0,0,0,0,0,0|linear,0,0,3,0,0,0,0,0,0
spline.motion=loop,6,3|2,Gate
```

### Camera の経路追従

1. 同じ Scene に Spline を持つオブジェクトと Camera を持つ別のオブジェクトを用意する。
2. Inspector の Camera → カメラ経路で Spline を検索するか、Hierarchy からドラッグする。
3. 開始距離と再生倍率を設定する。距離は World 単位で、倍率 1 は各区間の設定速度、0 は停止。
   ループは Spline 側で指定する。開始距離が全長を超えると、ループ時は周回し、それ以外は終点で止まる。
4. 使用する Camera はスクリプトから `SetMainCamera` で明示的に選ぶ。経路を設定しただけでは選択されない。

Play と App では有効な Camera を固定 Tick の Script 更新前に移動する。経路の指定を「なし」にすると通常の Camera に戻る。
経路を設定した Camera にスクリプトで位置や回転を上書きすると、次の Tick で再び経路の姿勢が適用される。

ローカルオフセットは接線追従が有効なら経路の向き、無効なら開始時の Camera の向きで回転する。
注視対象を指定した場合はオフセット適用後の位置から対象を向き、最後に視線周りのロールを度単位で加える。
注視対象が消失したり視点に重なったりした場合は直前の向きを保つ。経路が無効な間は再生時間も進まない。

## ゲーム機能の対応表

| 分野 | C# | SDK と結果の扱い |
|---|---|---|
| 物理・接触 | AddForce、AddImpulse、Raycast、SphereCast、CapsuleCast、OverlapBox、ObjectAt、OnCollision 系、OnTrigger 系 | `Behaviour::add_force/add_impulse/raycast/sphere_cast/capsule_cast/overlap_box`。Hit は HasHit の後に Object、Position、Normal、Distance を読む。複数結果は Count と添字で取得 |
| 移動 | NavigateTo、StopNavigation、NavigationStatus、HasArrived、IsUnreachable | `navigate_to/stop_navigation/navigation_status`。到着と到達不能を区別する |
| Camera | GetMainCamera、SetMainCamera、TrySetMainCamera、ClearMainCamera、SetCamera | `GameObject::main_camera/set_main_camera/set_camera`。画角は垂直方向のラジアン。名前で見つからないとき Try は変更しない |
| Camera Shake | PlayCameraShake、StopCameraShake、StopAllCameraShakes | `GameObject::play_camera_shake/stop_camera_shake`。回転振幅は度、時間は秒 |
| 画面座標 | ScreenPointToRay、WorldToScreenPoint | `GameObject::screen_point_to_ray/world_to_screen_point`。入力と同じ正規化座標。カメラ未選択時は IsValid が false |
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
