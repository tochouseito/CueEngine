# CueRuntime の C# 変換器

[対応する API 宣言](Contract.cs) とゲームの C# を Roslyn で構文・型検査し、1 ファイルにつき 1 つの C++ Behaviour と登録関数を生成する。実行時は既存の Script ABI と C++ コンパイラを使う。ゲームの C# は PowerShell で実行しない。製品 App に Roslyn や .NET の実行環境を要求しない。

## 使い方

Windows 版 PowerShell 7.4 以上を使用する。PowerShell に付属する Roslyn をビルド時に参照するため、この変換器用の NuGet 復元や DLL の複製は不要。PowerShell 7.7 で確認した。次の例は CueRuntime のルートから実行する。

```powershell
pwsh -NoProfile -File Compiler/Compile.ps1 -Source Compiler/Tests/RotateCube.cs -Output out/RotateCube.cpp -TypeId sample.RotateCube -Registration RotateCubeBehaviour
pwsh -NoProfile -File Compiler/Tests/Verify.ps1
pwsh -NoProfile -File Compiler/Compile.ps1 -SourceMap ../../Tests/Script/Project/ScriptSources.cueide -Output out/ScriptProject
pwsh -NoProfile -File Compiler/Tests/VerifyProject.ps1
```

[回転・移動の例](Tests/RotateCube.cs) にある `[Script]` の型 ID とクラス名をそれぞれ `-TypeId` と `-Registration` に一致させる。生成した C++ のコンパイルには CueEngine の Script SDK が必要。出力には生成物専用の新規パスを指定する。手書きのファイルを上書きしない。変換に失敗すると既存出力を残して終了コード 1 を返すため、呼び出し元はビルドを中断する。

## 現在の対象

| 項目 | 対応範囲 |
|---|---|
| 型とメタデータ | C# 10 の構文から 1 つの sealed class と `Cue.Behaviour`、`[Script(型ID, 表示名, スキーマ)]`、`[Property(ID, 表示名)]` を解釈する。数値には最小値・最大値も指定できる。ゲーム内部の列挙は識別子を既定値に使い、保存用の enum では各選択肢に永続 ID と表示名の `[Option(ID, 表示名)]` を指定する |
| フィールドとローカル変数 | bool、int、uint、long、ulong、float、double、非 null の string、Float2、Float3、ObjectRef、AudioRef、SceneRef、TableRef（ItemRow、ItemNameRow、EnemyRow）、State、入れ子の enum。フィールドは private、ローカルは初期値必須。State は Inspector への公開対象外 |
| 制御と演算 | if／else、return、基本的な四則・比較・論理・三項演算、代入。MathF の Sin、Cos、Sqrt、Abs、Min、Max。定数式は Roslyn で評価する |
| ライフサイクル | Awake、Start、OnEnable、FixedUpdate、Update、LateUpdate、OnDisable、OnDestroy、OnApplicationPause(bool)、OnApplicationFocus(bool)。Update は省略できる |
| 接触 | OnCollisionEnter／Stay／Exit と OnTriggerEnter／Stay／Exit。引数は Collision。Trigger 専用の入口を省いた場合は従来どおり同じ段階の OnCollision に届く |
| Transform | Position と Scale の取得・設定、各成分への操作、Rotate.X／Y／Z への度数の加減、Translate。Rotate は相対回転専用 |
| アニメーション | 速度 1 軸の設定には従来の SetAnimationSpeed を使う。Controller の入力には SetAnimationFloat、SetAnimationInt、SetAnimationBool、SetAnimationTrigger、ResetAnimationTrigger を使う。名前と型は Controller の宣言に合わせる。値は同じ Controller を参照する他の Object に伝播しない。[C# の入力例](Tests/AnimationInputs.cs) |
| 入力 | GameKey、MouseButton の押下・保持・解放。初回だけ入力フレームを読み同じコールバックの後続照会で再利用する。InputManager の Vector、Axis、ButtonDown、ButtonPressed、ButtonReleased |
| 参照・UI | Exists で ObjectRef を現在の Scene Instance で解決し、IsOther で接触相手と World・Index・世代まで照合する。Label、Button、Bar は画面内の正規化矩形で指定する |
| 追加 Scene・Prefab | Inspector では SceneRef と PrefabRef を割り当てる。LoadScene と SpawnPrefab は一つの実体ごとに SceneRequest を返す。SceneStatus の結果は SceneLoadState.Loading、Ready、Failed、Cancelled。公開前は CancelSceneLoad、Ready 後は UnloadScene で破棄を予約する。UnloadCurrentScene は呼び出した Script の所属実体を破棄する。要求は現在の World 内だけで使用し、保存や NativeCall の対象にしない |
| Effect | Inspector の EffectRef を ReplaceEffect で読み込み、未完了の差し替えを CancelEffectChange で取り消す。PlayEffect、PauseEffect、ResumeEffect、StopEffect で再生を制御する。OnEffectEvent(EffectEvent reason) で自然終了、停止、差し替え、再開、失敗、取消、Scene 破棄を区別する |
| Camera | SetMainCamera() は自身、SetMainCamera(名前) と SetMainCamera(target) は指定したカメラに切り替える。最後に[秒数を追加して補間](EngineApi.md#メインカメラを指定時間で切り替える)できる。名前の検索失敗はエラーになり、TrySetMainCamera では現在の選択を保つ |
| Camera Shake | [PlayCameraShake](EngineApi.md#カメラシェイクを再生停止する) で再生し、StopCameraShake(id) で個別停止、StopAllCameraShakes() で全停止する |
| Timeline | [Scene の演出を操作](EngineApi.md#scene-の-timeline)し、同じ Scene 実体の [OnTimelineEvent](EngineApi.md#演出イベントの受け取り) で単発、区間の開始・終了、状態復元を区別する |
| その他 | DeltaTime は秒。Report、throw new System.Exception(メッセージ) |

各 C# 文の前に元ファイルと行番号の `#line` を出力する。Roslyn のエラーは CS 番号、対応外の構文・識別子不一致などは CUE281 と行・列を報告する。明示的な例外には元のファイル名と行番号を含め、既存のゲームモジュールのエラー境界へ渡す。デバッグシンボルの生成と Visual Studio 側のブレークポイント解決は個別に検証する必要がある。

## プロジェクトの変換と呼び出し

CMake は ScriptSources.cueide の登録をまとめて解析する。型名の重複、未解決参照、継承循環を Roslyn で検査し、全件の変換に成功してから内容が変化した cpp だけを置換する。前の出力が残っていても変換エラー後の DLL は新規 Play に使用しない。単体変換はほかのファイルの型を参照しない場合に使う。

- [攻撃力計算](../../../Tests/Script/Project/Battle.cs) と [購読者](../../../Tests/Script/Project/Observer.cs) を参照。引数・戻り値、for、while、foreach、整数と列挙型の switch、break、continue に対応する。動的バインドと async は対象外。
- GetScript<T>(対象, インスタンスID) は呼び出し時に対象と有効性を照合する。ID を省略した場合は同型が一つだけなら解決できる。失効は null と比較でき、未解決のまま呼び出すと診断が返る。公開するのは同期の public メソッドと public event Action<T>。同じ購読者とメソッドを二度登録しても一度だけ呼ぶ。OnEnable で登録した購読は無効化時に外す。
- [数学 API](Contract.Math.cs) は行ベクトルで変換する。Quaternion の角度はラジアンで Transform.Rotate の増分は度。ゼロベクトルの正規化と逆行列の失敗はスクリプトのエラー境界に届く。乱数はインスタンスごとに SetRandomSeed を指定し、RandomRange は整数の上限を含み浮動小数の上限を含まない。
- [所持品の例](Tests/Inventory.cs) は値型と参照型、配列、List、Dictionary を使用する。スクリプトのヒープに属する参照を別のインスタンスに渡さない。文字列は UTF-8 の値として所有し、埋め込み NUL は使用できない。MathF などの計算は生成先の C++ 実装と浮動小数点設定に従う。
- [ゲーム API 対応表](EngineApi.md) に各操作の対象、失敗と取り消しの扱いを記載した。

整数式は Roslyn が決めた型へ演算前に昇格する。例えば int の変数と uint の変数は long で比較する。実行時の加減乗算と単項マイナスは既定の unchecked と同じ幅で折り返す。整数のゼロ除算は `DivideByZeroException`、符号付き最小値の −1 による除算は `OverflowException` として元ファイル名・行番号を添え、Script のエラー境界へ渡す。checked 式や未対応の明示変換は変換時に診断する。

CTest の `Cue.Script.Arithmetic` は固定の試験コードを .NET と生成 C++ で実行し、比較・算術・短絡評価と例外の種類を照合する。生成側では State の個数を使い、式・引数・代入先の評価順も検査する。

## Inspector の保存値

登録直後の Script はビルド前でも追加できる。ビルドに成功すると既定値を表示する。保存 ID を変える場合は `Formerly` で旧 ID を指定する。Inspector の「移行内容を確認」で改名、削除、型や制約の変更による既定値への復帰を確認し、「移行を適用」で確定する。操作は一度の Undo で取り消せる。

```csharp
[Property("amount", "個数", 0, 10, Heading = "持ち物", Description = "初期所持数", Formerly = "count")]
private int amount = 2;
[Property("points", "得点", ReadOnly = true)] private int[] points = {1, 2, 3};
[Property("flag", "内部状態", Hidden = true)] private bool flag = true;
```

整数は各型の範囲内で、Scene の数値として正確に往復できる ±9,007,199,254,740,991 まで保存できる。数値と bool の固定長配列は `points_0`、`points_1` のように要素ごとに保存する。1 つの Script につき配列要素を含めて 32 項目まで登録できる。

## Visual Studio と再ビルド

Editor で Script を追加するか、保存後に Visual Studio から Editor へ戻ると、Assets の更新時に `ScriptSources.cueide` と登録済みの C# を照合する。「Assets」の更新を手動で実行してもよい。構成ごとに内容を比較し、同じ保存内容の繰り返しでは自動ビルドしない。失敗・取消後に同じ内容で再試行する場合は「スクリプトをビルド」を選ぶ。

Visual Studio で C# の入力補完を使う場合は、生成したワークスペースの `CueScripts.csproj` を開く。登録したファイルと使用中の SDK の `Contract*.cs` が含まれる。コンパイラーの対応範囲外の構文はゲームのビルド時に診断する。エラーが出たら Editor の「スクリプト」メニューから診断を選ぶと、登録済みの C# の該当行へ移動できる。

## Play 中の Hot Reload

通常の Play では更新の合間に新しい DLL の読み込みを試みる。再生中に「スクリプトをビルド」を選んだ場合も同じ処理を行う。デバッガーを接続する Debug Play は対象外。交換が成功しても World、実行中の Scene、Entity と Play の Session は同じまま維持される。

- ABI 29 の SDK で登録した永続項目は、現在の値を型・項目 ID と制約が一致する候補へ引き継ぐ。追加項目には既定値が入る。非永続値、ローカル変数、実行中の要求、任意のオブジェクトグラフは引き継がない。
- 購読は `Start` または `OnEnable` で登録する。候補の初期化でも呼び直し、保存値は初期化後にも戻す。動的に `Update` で追加した購読は再登録が必要になる。
- 候補の初期化と旧世代の終了中は、既存 World の変更や外部 I/O を伴う Engine API を制限する。Entity の検索や Transform の参照は行える。初期化時に書き込みが必要な Script は再生を停止してからビルドする。ネイティブの外部操作は巻き戻せない。
- 値の不一致、候補の初期化失敗、対象外の DLL では旧世代で再生を続ける。保存 ID、項目の削除、型変更を伴う編集は再生終了後に Inspector で移行を確認する。

## 実行順と通知

ABI 29 で追加した入口は [Lifecycle.cs](Tests/Lifecycle.cs) を参照。旧 ABI 2〜28 のゲームは既存の入口で更新する。新しい通知を利用する場合は、ゲームと Host の SDK を揃えて再ビルドする。

1. 設定を反映した後、初めて有効になる割り当てごとに `Awake`、`Start` を実行する。同じ更新で開始する全員の `Start` が終わってから、割り当て順に `OnEnable` を呼ぶ。
2. Play と製品 App のシミュレーションは固定 Tick で進む。各 Tick で `FixedUpdate`、`Update`、物理更新と接触通知、`LateUpdate` の順に実行する。描画フレームあたりの Tick 数は一定とは限らない。通常の C# では省略した更新や空の更新は実行リストに入らない。NativeBase は独自処理と非同期要求を維持するため全入口を受け取る。
3. 入力の捕捉が変わった Tick は、固定更新の前に通知する。最初の Tick は基準値を記録し、捕捉解除時は `OnApplicationFocus(false)`、`OnApplicationPause(true)`、復帰時は `OnApplicationPause(false)`、`OnApplicationFocus(true)` の順となる。休止通知だけでゲーム時間は止まらない。
4. 無効化時は `OnDisable`、再有効化時は `OnEnable` を呼ぶ。無効化・破棄予約した相手へのイベントは同じ Tick から届かない。開始した割り当てを削除したときやゲーム停止時は、必要な無効化と終了処理の後に `OnDestroy` を一度だけ呼ぶ。所属 Entity はすでに失効している場合がある。

Windows の [Cue.Script.LifecycleSession](../../../Tests/Script/LifecycleSessionTests.cpp) は同じ Script を Play 用の DLL と製品用の静的登録として共通の GameSession で実行する。Kinematic が Trigger に入り、留まり、離れて壁に当たるときの通知と、入力捕捉の切替、各更新、終了処理の順序を照合する。

## 所持品などのユーザー定義型

[Inventory.cs](Tests/Inventory.cs) に、装備配列、所持品リストと ID 検索用の辞書を組み合わせた例がある。
継承のない class と struct に、インスタンスフィールドと get/set の自動プロパティを宣言できる。
初期化はオブジェクト初期化子を使う。独自のコンストラクター・型内のメソッド・継承には未対応。
struct は代入時に値を複写し、class とコレクションは同じインスタンスを参照する。
大きなデータは class にまとめ、複数のスロットで参照を共有できる。

- 配列は一次元とジャグ配列。Length、添字、foreach に対応する。
- List は Count、添字、Add、Contains、IndexOf、Remove、RemoveAt、Clear、foreach に対応する。
- Dictionary は整数・bool・string キーで、Count、添字、Add、TryAdd、ContainsKey、TryGetValue、Remove、Clear と Key/Value の foreach に対応する。列挙順は保証しない。
- List と Dictionary の列挙中に要素を追加、削除、置換すると次の反復で失敗する。範囲外、未登録キーの参照、重複追加、null の参照先へのアクセスも例外になる。
- 同じ Behaviour の private メソッドへ受け渡せる。別インスタンスへは持ち出せない。Inspector 用の固定長配列は要素単位で編集する。

## 参照の所有と回収

[参照と循環の例](Tests/References.cs) の `new State(5)` はその Behaviour の `ManagedHeap<ManagedState>` に値を作る。`Value` は double、`Next` と `Other` は同じインスタンス内の強参照。初期値は null で、参照先を持たない状態での読み書きは `Cue.State.null` として報告する。ユーザー定義の参照型・コレクションには独立した Heap を使う。従来の State をその要素に入れることはできない。どちらも不要な Script では Heap を生成しない。

例外時は、呼び出した C# のファイル名と行番号を内側から順に記録する。TracyX 接続時は `型ID.メソッド名` に CPU 時間と確保バイト数、`GC.型ID` に回収時間と回収個数を記録する。
[測定条件と結果](../../../../Docs/Research/M27-Collections-GC.md) を参照。

参照の生成・変更がある場合、最外側のコールバックを抜けるときにフィールドから到達できない値を循環も含めて回収する。途中の return や例外も対象。ローカル変数を保護するため、再入先や補助メソッドの終了時には回収しない。`StateCount` は現在の未回収数で、そのコールバックで切断した参照は次回の呼び出しで除かれる。解放済みの領域は次の生成に再利用し、ページはインスタンス破棄時に返却する。Inspector、他のインスタンス、ネイティブメソッドには State を渡せない。

## ゲーム固有の C++ 補助処理

他の Script を参照する処理、セーブ、表の行の読み出しなどは、ゲームの抽象基底クラスへ委譲できる。C# から呼び出す名前と型を宣言する。

```csharp
using Cue;

[Script("game.Guard", "Guard", 1)]
[NativeBase("Native/GuardState.h", "game::GuardState")]
public sealed class Guard : Behaviour
{
    [Property("target", "Target")] private ObjectRef target;
    [NativeCall("in_range")] private extern bool InRange(ObjectRef other);
    [NativeCall("strike")] private extern void Strike();

    protected override void Update()
    {
        if (Exists(target) && InRange(target))
        {
            Strike();
        }
    }
}
```

ゲーム側の `Native/GuardState.h` で `cue::Behaviour` から公開継承した抽象クラスを定義し、例では `void update() override = 0;` とする。生成型がコールバックを実装し、登録・生成・プロパティ設定を担当する。呼び出し先は通常の protected または public メンバー関数。例では `bool in_range(const cue::ScriptObjectRef &a_other) const` と `void strike()` を実装する。値または const 参照の引数、値または void の戻り値をコンパイル時に照合する。衝突情報はコールバック内でのみ `const cue::ScriptCollision &` として受ける。列挙値を引き渡す場合は C# で明示的に int に変換する。

同じモジュールの別の型からは `with_script<game::GuardState>` で実体を借用できる。同一の基底型を複数の登録に使うと型を一意に解決できないので、公開する基底型は Script ごとに分ける。照合する型だけを基底にし、Factory とプロパティの Setter は生成された具体型を使う。

ヘッダー指定は `Native/` 以下の相対パスで拡張子は .h または .hpp。呼び出し先の指定は識別子のみ。実装する C++ はゲームモジュールと同じ権限を持つので、ビルドする前に内容を確認する。
