# CueRuntime の C# 変換器

[対応する API 宣言](Contract.cs) とゲームの C# を Roslyn で構文・型検査し、1 ファイルにつき 1 つの C++ Behaviour と登録関数を生成する。実行時は既存の Script ABI と C++ コンパイラを使う。ゲームの C# は PowerShell で実行しない。製品 App に Roslyn や .NET の実行環境を要求しない。

## 使い方

Windows 版 PowerShell 7.4 以上を使用する。PowerShell に付属する Roslyn をビルド時に参照するため、この変換器用の NuGet 復元や DLL の複製は不要。PowerShell 7.7 で確認した。次の例は CueRuntime のルートから実行する。

```powershell
pwsh -NoProfile -File Compiler/Compile.ps1 -Source Compiler/Tests/RotateCube.cs -Output out/RotateCube.cpp -TypeId sample.RotateCube -Registration RotateCubeBehaviour
pwsh -NoProfile -File Compiler/Tests/Verify.ps1
```

[回転・移動の例](Tests/RotateCube.cs) にある `[Script]` の型 ID とクラス名をそれぞれ `-TypeId` と `-Registration` に一致させる。生成した C++ のコンパイルには CueEngine の Script SDK が必要。出力には生成物専用の新規パスを指定する。手書きのファイルを上書きしない。変換に失敗すると既存出力を残して終了コード 1 を返すため、呼び出し元はビルドを中断する。

## 現在の対象

| 項目 | 対応範囲 |
|---|---|
| 型とメタデータ | C# 10 の構文から 1 つの sealed class と `Cue.Behaviour`、`[Script(型ID, 表示名, スキーマ)]`、`[Property(ID, 表示名)]` を解釈する。float と double は最小値・最大値も指定できる。入れ子の enum は各選択肢に永続 ID と表示名の `[Option(ID, 表示名)]` を指定する |
| フィールドとローカル変数 | bool、int、uint、ulong、float、double、非 null の string、Float2、Float3、ObjectRef、AudioRef、SceneRef、TableRef（ItemRow、ItemNameRow、EnemyRow）、State、入れ子の enum。フィールドは private、ローカルは初期値必須。整数と State は Inspector への公開対象外 |
| 制御と演算 | if／else、return、基本的な四則・比較・論理・三項演算、代入。MathF の Sin、Cos、Sqrt、Abs、Min、Max。定数式は Roslyn で評価する |
| ライフサイクル | ブロック形式の Start、Update（必須）、OnEnable、OnDisable、OnCollisionEnter／Stay／Exit。接触相手の IsTrigger を照会できる |
| Transform | Position と Scale の取得・設定、各成分への操作、Rotate.X／Y／Z への度数の加減、Translate。Rotate は相対回転専用 |
| アニメーション | 速度 1 軸の設定には従来の SetAnimationSpeed を使う。Controller の入力には SetAnimationFloat、SetAnimationInt、SetAnimationBool、SetAnimationTrigger、ResetAnimationTrigger を使う。名前と型は Controller の宣言に合わせる。値は同じ Controller を参照する他の Object に伝播しない。[C# の入力例](Tests/AnimationInputs.cs) |
| 入力 | GameKey、MouseButton の押下・保持・解放。初回だけ入力フレームを読み同じコールバックの後続照会で再利用する。InputManager の Vector、Axis、ButtonDown、ButtonPressed、ButtonReleased |
| 参照・UI | Exists で ObjectRef を現在の Scene Instance で解決し、IsOther で接触相手と World・Index・世代まで照合する。Label、Button、Bar は画面内の正規化矩形で指定する |
| 追加 Scene・Prefab | Inspector では SceneRef と PrefabRef を割り当てる。LoadScene と SpawnPrefab は一つの実体ごとに SceneRequest を返す。SceneStatus の結果は SceneLoadState.Loading、Ready、Failed、Cancelled。公開前は CancelSceneLoad、Ready 後は UnloadScene で破棄を予約する。UnloadCurrentScene は呼び出した Script の所属実体を破棄する。要求は現在の World 内だけで使用し、保存や NativeCall の対象にしない |
| Effect | Inspector の EffectRef を ReplaceEffect で読み込み、未完了の差し替えを CancelEffectChange で取り消す。PlayEffect、PauseEffect、ResumeEffect、StopEffect で再生を制御する。OnEffectEvent(EffectEvent reason) で自然終了、停止、差し替え、再開、失敗、取消、Scene 破棄を区別する |
| その他 | DeltaTime は秒。SetMainCamera() は自身、SetMainCamera(名前) は対象未検出を失敗とし、TrySetMainCamera(名前) は検索失敗時に変更しない。Report、throw new System.Exception(メッセージ) |

各 C# 文の前に元ファイルと行番号の `#line` を出力する。Roslyn のエラーは CS 番号、対応外の構文・識別子不一致などは CUE281 と行・列を報告する。明示的な例外には元のファイル名と行番号を含め、既存のゲームモジュールのエラー境界へ渡す。デバッグシンボルの生成と Visual Studio 側のブレークポイント解決は個別に検証する必要がある。

補助メソッドには引数なし、または Collision を一つ取る private void を使用する。ループ、配列、任意のクラス生成、動的バインド、async は未対応。文字列は UTF-8 の値として所有し、埋め込み NUL は使用できない。MathF などの計算は生成先の C++ 実装と浮動小数点設定に従う。整数演算は型の範囲内で使い、0 で除算しない。

## 参照の所有と回収

[参照と循環の例](Tests/References.cs) の `new State(5)` はその Behaviour の `ManagedHeap<ManagedState>` に値を作る。`Value` は double、`Next` と `Other` は同じインスタンス内の強参照。初期値は null で、参照先を持たない状態での読み書きは `Cue.State.null` として報告する。State を使わない Script にはヒープも回収処理も生成しない。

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
