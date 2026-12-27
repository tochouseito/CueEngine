# Dungeon の CueRuntime 移行例

`0.1.0-preview.45` の Dungeon を基に、登録されている 8 型のライフサイクルとプロパティを C# へ手動移植した例です。ゲームは CueRuntime が生成した C++ と、このフォルダーの [Native](Native) にある補助処理を同じモジュールにリンクして動きます。既存の Scene・Prefab が参照する `game.` で始まる型 ID、スキーマ 1、登録名、プロパティ ID、列挙値の保存 ID を維持します。

## 別フォルダーに移行する

元の Dungeon と CueEngine を同じ親フォルダーに用意します。Dungeon のコンテンツを取得し、ゲームと Editor を閉じてください。Windows の PowerShell 7.4 以上で CueEngine のリポジトリルートから実行します。

```powershell
$tool = './Tools/CueRuntimeMigration'
$options = @{
    Project = '../Dungeon/Dungeon.cueproj'
    Scripts = "$tool/Examples/Dungeon"
    ReplaceNativeSources = $true
    TargetEngineVersion = (Get-Content Engine/Version.json -Raw | ConvertFrom-Json).version
}

# 出力先を指定しない段階では移行候補の確認だけを行う
$plan = & "$tool/Migrate.ps1" @options | ConvertFrom-Json
$plan.Scripts | Format-Table TypeId, Registration, Method
$plan.OtherNativeFiles
$plan.NeedsManualPort
```

8 型が `supplied`、`NeedsManualPort` が `0` なら、各登録に対応する移植例があります。これは型名とファイルの照合です。手元の Dungeon を改変している場合は、ゲームの差分を各 `.cs` と `Native/` に反映してから進めてください。

```powershell
# 退避先と移行先の親だけを作る。子フォルダーは新規のパスにする
$work = New-Item -ItemType Directory -Path "../Dungeon-Migration-$([guid]::NewGuid().ToString('N'))"
& "$tool/Migrate.ps1" @options -Backup "$($work.FullName)/Before" -Destination "$($work.FullName)/After"
```

- `Before/Project` は元の SDK を指定した退避用コピーです。元のプロジェクトを変更せず、`After/Dungeon.cueproj` だけを `scriptMode=cue-runtime` と指定した SDK に切り替えます。
- `-ReplaceNativeSources` は移行先の `Assets/Source` で元の C++ ソース・ヘッダーと CMake 定義を置き換えます。既存の独自ヘルパーやビルドオプションは自動移植されません。移行先の Play 用 DLL と製品 App 用の静的ライブラリの両方に `Native/*.cpp` が組み込まれます。
- 旧 SDK 向けに別フォルダーへ復元する場合は `& "$tool/Restore.ps1" -Backup "$($work.FullName)/Before" -Destination "$($work.FullName)/Restored"` を使います。退避対象と除外ファイルは[移行と復旧の手順](../../README.md)を参照してください。

## C# とネイティブ補助処理の分担

| Script | C# 側で決める動作 | ネイティブ側に残る処理 |
|---|---|---|
| [DungeonCamera](DungeonCamera.cs) | Start で自分をメインカメラに指定 | 親子の姿勢計算は Engine が担当 |
| [PlayerMovement](PlayerMovement.cs) | 弱い入力の強さを残した移動、斜め移動の上限、固体への進入通知 | 追加のゲーム専用処理なし |
| [PickupTrigger](PickupTrigger.cs) | 入口と拾得範囲の識別、退出表示、再有効化と接触相手消失時の処理 | 追加のゲーム専用処理なし |
| [DungeonTitle](DungeonTitle.cs) | 新規開始の確認、再開、展示モード、設定画面、読み込み中の操作抑止 | [旧セーブからの再開先復元と表示用の文字列整形](Native/DungeonTitle.h) |
| [DungeonRun](DungeonRun.cs) | 開始時の設定、移動、防御、攻撃の選択、帰還時のクリア判定、再挑戦の順序 | [テーブル参照、攻略状態、戦闘計算、所持品、購入・装備、パネル操作、報酬と保存の重複防止](Native/DungeonRun.cpp) |
| [DungeonEnemy](DungeonEnemy.cs) | 索敵、追跡、一振りごとの被弾、予備動作と攻撃間隔、討伐、再出現 | [初期姿勢、ワールド位置の取得、戦闘結果の通知](Native/DungeonEnemy.h) |
| [DungeonFeature](DungeonFeature.cs) | 鍵による開扉、バリアの表示、罠の間隔、挑戦ごとの復元 | [解錠、音声とダメージの反映](Native/DungeonFeature.h) |
| [DungeonPickup](DungeonPickup.cs) | 拾得物の種類、所持上限時の再試行、取得後の非表示、再挑戦時の再配置 | [プレイヤーの所持品への反映](Native/DungeonPickup.h) |

`[NativeBase]` は各 Script の抽象基底を指定します。`[NativeCall]` は型を検査して同じインスタンスの補助メソッドを呼び出します。敵・扉・拾得物は [DungeonParticipant.h](Native/DungeonParticipant.h) を共用し、`with_script<DungeonRun>` でプレイヤーを参照します。呼び出しを越えて Script のポインターは保持せず、挑戦番号や攻撃情報を値で受け取ります。

[DungeonUi.cpp](Native/DungeonUi.cpp) は攻略画面、音量操作、非同期の章移動と元シーンのアンロードを扱います。[DungeonStorage.cpp](Native/DungeonStorage.cpp) は音量設定とキャンペーンの保存、旧セーブの読み込みを担当します。これらのヘルパーに独立した Script 登録はありません。

## 検証時の注意

**元プロジェクトと移行先はセーブ先を共有します。** Windows では通常の `%LOCALAPPDATA%\Dungeon` に `campaign.txt` と `audio.txt` を保存します。プロジェクトのバックアップにこの 2 ファイルは含まれません。通常プレイで既存セーブを使う前に別途退避してください。環境変数 `DUNGEON_EXHIBITION=1` では `Exhibition` サブフォルダーを使い、タイトルでセーブ再開を行いません。

[実行試験](../../Tests/DungeonScripts.cpp) はカメラ、移動、Trigger を同じ入力で比較するための試験です。ゲーム全体の確認は移行先を現在の SDK で開き、Play・Debug Play・製品 App で次の順に進めます。

1. タイトルで設定を変え、新規開始と既存セーブからの再開を別々に確認する。
2. 剣の購入と装備、拠点からの出発、攻撃と防御、扉の解錠と罠の間隔を確認する。
3. 番人の討伐とアイテム回収が一度ずつ反映され、敗北後に再挑戦すると復元されることを確認する。
4. 部品を持って帰還し、報酬が一度だけ付与され、次の章とタイトルからの再開先が一致することを確認する。
