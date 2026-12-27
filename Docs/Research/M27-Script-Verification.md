# M27　CueRuntime スクリプトの実装と検証

2026-12-28 に Windows x64 で確認した。[M27](https://github.com/tochouseito/CueEngine/milestone/28) の対象は CueRuntime の C# 変換器と実行環境、Editor、ゲーム側の移行例。新しいコールバックや Hot Reload を使う場合は、ゲーム側も同じ SDK でビルドする。

## 対応表

| Issue | 実装と確認内容 | 試験・資料 |
|---|---|---|
| #302 | 符号の異なる整数の比較や算術の変換を C# と生成 C++ で照合。対応外の式は元のファイルと位置を診断する | [算術試験](../../Engine/Tests/Script/CompareScriptArithmetic.ps1) |
| #303 | 登録ファイルをまとめて型検査し、別のソースの型やメソッドを解決する。不正な入力で旧生成物を置換しない | [変換器の試験](../../Engine/Source/CueRuntime/Compiler/Tests/Verify.ps1) |
| #304・#305 | 引数と戻り値、反復と分岐、ベクトルや回転、乱数を使う C# を変換して実行。ゼロ長ベクトルなどの失敗を含む | [Battle](../../Engine/Tests/Script/Project/Battle.cs)、[Project 試験](../../Engine/Tests/Script/Project/ProjectTests.cpp) |
| #306 | Inspector の登録情報、既存値の移行と Undo、編集時と実行時の検証を接続 | Cue.Editor.ScriptUi、Cue.Editor.ScriptController、Cue.Script.ReflectionPlay |
| #307・#308 | オブジェクトとコンポーネント、型付きスクリプトとイベントを使う。失効・再入・再有効化を検証 | [API 対応表](../../Engine/Source/CueRuntime/Compiler/EngineApi.md)、[Observer](../../Engine/Tests/Script/Project/Observer.cs) |
| #309・#310 | ユーザー定義型と配列・List・Dictionary を導入。値と参照の扱い、循環、範囲外、列挙中の変更と回収を確認 | [所持品と GC の計測](M27-Collections-GC.md) |
| #311 | Play の DLL と App の静的登録で、初期化・有効化・休止・再開・物理接触・終了の順序を照合 | [LifecycleSessionTests](../../Engine/Tests/Script/LifecycleSessionTests.cpp) |
| #312 | C# からゲームに使う共通 API を呼び出し、Play と Product の保存領域で同じ操作を検証。保存要求の成功とディスクへの反映を区別 | [EngineApiTests](../../Engine/Tests/Script/EngineApiTests.cpp)、Dungeon 全章試験 |
| #313 | 登録や依存する型の変更に応じて生成物を更新。生成内容が同じファイルの更新を省く。日本語パス、構成切替、古い成果物の拒否を検証 | Cue.Project.GameSdkCMake、Cue.Project.GameWorkspace、Cue.Script.GameConfigurations |
| #314 | Visual Studio で Debug Play に接続。RotateCube.cs の 15 行目から 16 行目へ進み、25 行目の制御された例外後に再接続・正常停止。CPU と GC は別途計測 | [デバッガー試験](../../scripts/verify_vs_debug_play.ps1)、[TracyX 計測](M27-Collections-GC.md) |
| #315 | 構成が同じ間は実行リストを再利用。疎・密な配置で呼出回数、CPU 時間と確保量を比較 | [実行リストの検証](M27-14-Script-Schedule.md) |
| #316 | 読み取り専用の割当解決を並列化。Play 中の DLL 交換では保存値と購読を復元し、初期化失敗時は元の DLL を維持 | Cue.Script.Runtime、Cue.Script.ReflectionPlay、[Hot Reload の条件](../../Engine/Source/CueRuntime/Compiler/README.md) |
| #317 | Dungeon の 8 スクリプトを共通 API と C# に移行。移行前後で全 3 章の進行順とセーブを比較し、旧セーブからの再開も確認 | [移行手順](../../Tools/CueRuntimeMigration/Examples/Dungeon/README.md)、[全章の実測](../../Tools/CueRuntimeMigration/Tests/DungeonValidation/README.md) |

## 検証時の前提

- Script、Editor、プロジェクト生成、GameSession などの Debug 回帰試験は 34 件。初回に 33 件が成功した。新しい C# 診断で例外の本文と行番号を返すため、残りの Cue.Script.GameConfigurations では標準例外とメッセージを持たない例外を分け、Debug・Development・Release の DLL で再試験して成功した。
- 追加の Cue.RotateCube.CueRuntime では、Editor の Transform 編集・再読込、Play と Debug Play の回転と編集値の隔離、Release App のビルドと起動、Cook 済みデータによる描画と回転が成功した。
- Debug ビルドには隔離した RotateCube のプロジェクトを指定した。テスト用 DLL、PlayHost、App は同じヘッダーから再生成する。生成済み DLL を残したまま ABI の異なるビルドを混ぜない。
- 通常の Play で Hot Reload が引き継ぐのは ABI 29 の互換な永続項目。Debug Play、関数のローカル変数、進行中の非同期要求、任意の参照グラフは引き継がない。購読は Start または OnEnable で確立する。
- ユーザー定義の参照型は各 Behaviour のヒープが所有する。World の変更や任意の Update の並列実行は行わない。対応する構文・型・API は[変換器の仕様](../../Engine/Source/CueRuntime/Compiler/README.md)を参照する。
- Dungeon の製品経路には Windows x64 の Debug App を使った。全章の計測にはフレーム待機や通信を含む。スクリプト単体の処理時間との比較には使えない。
