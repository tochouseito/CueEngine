# M26-06　型情報と Script の保存・編集

[#280](https://github.com/tochouseito/CueEngine/issues/280) は [#166](https://github.com/tochouseito/CueEngine/issues/166) で導入した永続 ID と既存の Script ABI を引き継ぐ。表示名や C++ の列挙値を保存キーに使わない。旧ファイルを読み込んだだけではスキーマを更新しない。

## 所有と対応付け

| 層 | 正本 | 役割 |
|---|---|---|
| CueRuntime | [Reflection.h](../../Engine/Source/CueRuntime/Public/CueRuntime/Reflection.h) | 型 ID、スキーマの受け入れ条件、値種別、参照先、編集と保存の可否。文字列を借用し、Engine の型を参照しない |
| Foundation | [PropertyMetadata.h](../../Engine/Source/Foundation/Public/Foundation/PropertyMetadata.h) | 既存の公開 Include を維持する。Transform も同じ型情報を使用する |
| ScriptData | [ScriptData.h](../../Engine/Source/ScriptData/Public/ScriptData/ScriptData.h) | ABI の数値、型情報、保存タグの対応を `k_scriptPropertyFormats` に集約。宣言ごとに既定値・列挙候補・Asset の種類を所有する |
| Script SDK | [Module.h](../../Engine/Source/Script/Public/Script/Module.h) | メンバーへの登録と Setter を対にして生成する。対応表のない種別はコンパイル時に拒否する |
| Editor | [ScriptInspectorPanel.cpp](../../Engine/Source/EditorUi/Private/ScriptInspectorPanel.cpp) | 入力欄を値種別から選び、未解決の参照を ID 付きで表示する。選択候補の種類も照合する |
| Scene・Prefab | [Scene.cpp](../../Engine/Source/Scene/Private/Scene.cpp) | 保存タグを共通の対応表で復号・記録する。型情報を取得できない状態でも既存の割り当てを保存できる |
| ScriptRuntime | [ScriptSystem.cpp](../../Engine/Source/ScriptRuntime/Private/ScriptSystem.cpp) | DLL の型情報を使って値を解決し、実行用の割り当てを作る。編集データを上書きしない |

## 既定値と移行

[resolve_script_descriptor](../../Engine/Source/ScriptData/Private/ScriptData.cpp) は登録時に検証済みの型情報を受け取り、既存の型 ID とインスタンス ID、有効状態を保った新しい値を返す。保存値はプロパティ ID で照合し、未指定の項目だけに既定値を補う。

| 用途 | 対象 |
|---|---|
| `All` | Inspector 表示と Play の初期化。非保存項目も既定値を使う |
| `Persistent` | 新規割り当て。読み取り専用でも保存対象なら含める |
| `Editable` | Inspector のコピー。編集と保存の両方が許可された値だけを渡す |

旧スキーマにある項目の削除、種別変更、保存対象からの除外、不明な列挙 ID は自動変換しない。不明な型には `Script.type_missing`、新しすぎるスキーマには `Script.schema_mismatch` と型 ID・バージョンを返し、Inspector は保存済みの設定を読み取り専用で表示する。

参照は空欄、組み込み Mesh、現 Scene 内の Object、Catalog 内の Scene・Prefab・Asset を区別する。Editor の候補から消えた参照は、元の ID を残して再割り当てを促す。直接編集・貼り付け・リセットの確定時に対象を再照合する。実行時にまだロードされていない Asset の常駐を強制しない。

## 回帰試験

| CTest | 観測対象 |
|---|---|
| `Cue.Scene.Script` | 旧スキーマ、既定値、非保存項目、未知の型、未対応スキーマ、Scene と Prefab の保存・再読込 |
| `Cue.Script.ReflectionPlay` | [専用 DLL](../../Engine/Tests/Script/ReflectionGame.cpp) の型記述を子プロセスから取得し、[Inspector の貼り付けと同じ Editor API](../../Engine/Tests/Script/ReflectionPlayTests.cpp) で数値・列挙・Object・Model を変更。Undo／Redo、再読込、子の start で実値と非保存の初期値を確認し、停止後の正本を照合 |
| `Cue.Editor.ScriptUi` | ImGui の入力と参照選択、移行警告、Play 中と編集時の入力の分離 |
| `Cue.Script.Sdk`・`Cue.Script.Runtime` | 登録と Setter、ABI の検証、Script のライフサイクル |
| `Cue.Editor.Script`・`Cue.Scene.Prefab` | 編集履歴・割り当ての同一性、Prefab の展開 |

統合試験は一時的なメモリ上の Scene とヘッドレスの Play 子を使う。マウスでの入力と Inspector のレイアウトはこの試験の対象外で、ImGui の回帰試験と分けている。
