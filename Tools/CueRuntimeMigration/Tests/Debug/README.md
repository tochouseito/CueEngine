# CueRuntime 変換後のブレークポイント検証

Windows x64、Visual Studio 2026、CMake、PowerShell 7.4 以上、Windows SDK の Debugging Tools for Windows が必要。あらかじめ同一のソースから Debug 版の `Cue.Script.lib` と `Cue.ScriptData.lib` をビルドしておく。

リポジトリルートで実行する。

```powershell
pwsh -NoProfile -NonInteractive -File Tools/CueRuntimeMigration/Tests/Debug/Verify.ps1
```

`-EngineBuild` で既存の Engine ビルドディレクトリ、`-Cdb` で x64 版 cdb.exe のパスを指定できる。毎回、`out/rt-call-debug-<ID>` で [C# 入力](../../../../Engine/Source/CueRuntime/Compiler/Tests/Callback.cs) から C++ とテスト専用の実行ファイルを作成する。CDB はここでビルドしたプログラムだけを起動する。デバッグ記録は同じディレクトリの `Session.log` に残す。

## 合格条件

| 順 | 確認する内容 |
|---|---|
| 1 | [Microsoft のソース行指定](https://learn.microsoft.com/en-us/windows-hardware/drivers/debuggercmds/source-line-syntax) を使い `Callback.cs` の18行に停止。コールスタックに `Generated_Callback::update` と元のファイル名・行番号がある |
| 2 | 継続すると同ファイルの21行に停止 |
| 3 | 再開して C++ 例外の最初の通知で停止。元の21行を確認 |
| 4 | 例外をプログラムへ渡す。[テスト](../CallbackTests.cpp) で `Callback.cs(21): callback limit` と一致するときだけ終了コード0を返す。CDB で対象プログラムの終了コードを確認 |

生成されたコード、実際の Script 登録、プロパティ設定、`start()` と `update()` を実行する。単体のネイティブデバッガー試験のため、Visual Studio の UI、Debug Play の自動アタッチ、C# 変数名でのウォッチ、最適化ありのソース対応はこの試験の対象外。

## Visual Studio と CueEditor の実機試験

Windows x64 で CueRuntime 版の RotateCube を検証専用に作成し、ゲーム構成を Debug にする。
テンプレートと既存プロジェクトは変更しない。検証用の `Assets/Source/RotateCube.cs` を次の内容にして保存する。

```csharp
using System;
using Cue;

[Script("sample.RotateCube", "Rotate Cube", 1)]
public sealed class RotateCubeBehaviour : Behaviour
{
    [Property("speed", "Speed (degrees/sec)", -36000, 36000)]
    private float speed = 90f;
    [Property("isRotating", "Rotate")]
    private bool rotating = true;
    private float count;

    protected override void Start()
    {
        SetMainCamera("Camera");
        count = 0f;
    }

    protected override void Update()
    {
        count += 1f;
        Transform.Rotate.Y += speed * DeltaTime;
        if (rotating && count >= 3f)
        {
            throw new Exception("VS281 controlled exception");
        }
    }
}
```

1. Visual Studio で検証用の Assets フォルダーを開き、15 行目と 21 行目に F9 でブレークポイントを置く。CueEditor から Debug Play を開始し、手動アタッチなしで `CuePlayHost.exe` の 15 行目に停止することを確認する。15 行目のブレークポイントを解除し、F10 で 16 行目に進み、F5 で最初の更新の 21 行目に停止することを確認する。
2. 21 行目のブレークポイントを解除する。F10 で 22 行目、23 行目に順に移り、ローカルの `this` で `m_count` が 0 から 1 に増えることを確認する。CueRuntime はネイティブコードに変換するため、メンバー名は生成後の表記になる。
3. Visual Studio の「例外設定」で C++ Exceptions の `cue::Error` をスロー時に中断するようにして F5 で続行する。通常のブレークポイントなしで 25 行目に停止し、カウンターが 3 になっていることを確認する。例外設定を元に戻して続行し、CueEditor に `RotateCube.cs(25): VS281 controlled exception` が出ることを確認する。
4. 同じ Editor で、21 行目を残し、22〜26 行目をテンプレートの `if (rotating)` と回転処理に戻す。24 行目にブレークポイントを設定して Debug Play を再実行する。別の PID で停止することを確認し、ブレークポイントを解除して続行する。Game View の Cube が回転し、前回のエラーが現在の状態欄に残らないことを確認する。
5. Visual Studio の接続先 PID、親の CueEditor、検証用のゲーム DLL のパスを照合し、このセッションの Play 子プロセスだけを異常終了させる。終了診断が表示され、同じ Editor で通常 Play を開始できること、Cube が再び回転し、Script 欄に旧 Debug Play の失敗が残らないことを確認する。
6. 通常 Play を停止し、Inspector の回転が編集時の値に戻ることを確認する。再度 24 行目にブレークポイントを設定して Debug Play を開始する。新しい PID で停止したらブレークポイントを解除して続行し、Game View と Inspector の両方で回転を確認して停止する。
