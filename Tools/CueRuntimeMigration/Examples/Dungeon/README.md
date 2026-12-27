# Dungeon の CueRuntime 移行例

本体の 8 種のスクリプト、攻略 UI、セーブの検証を C# で実装する。型 ID、登録名、スキーマ、プロパティ ID、列挙の保存値は既存の Scene・Prefab に合わせる。移行元のソースとアセットは別途用意する。旧版との比較用 Native フォルダーは移行先に含めない。

## 移行と復元

ソースまたは展開済み SDK のルートで実行する。バックアップと移行先には存在しない別々のフォルダーを指定する。旧ゲームを編集している場合は、先に差分を C# の例にも反映する。

~~~powershell
$tool = 'Tools/CueRuntimeMigration'
$work = Join-Path (Split-Path $PWD -Parent) ('Dungeon-' + [guid]::NewGuid().ToString('N'))
$plan = @{
    Project = '../Dungeon/Dungeon.cueproj'
    Scripts = "$tool/Examples/Dungeon"
    ScriptOnly = $true
    TargetEngineVersion = (Get-Content Engine/Version.json -Raw | ConvertFrom-Json).version
}
& "$tool/Migrate.ps1" @plan
New-Item -ItemType Directory -Path $work | Out-Null
& "$tool/Migrate.ps1" @plan -Backup "$work/Before" -Destination "$work/After"
~~~

最初の出力で NeedsManualPort が 0 か確認する。二回目は Shared の共通コードを組み込んだ 8 本をまとめて型検査する。After/Dungeon.cueproj を同じ SDK の Editor で開き、Build Scripts を実行する。Windows 製品はビルド設定から出力する。復元は [移行手順](../../README.md) の Restore.ps1 を使い、Before/Project を直接編集しない。

- DungeonCamera、PlayerMovement、PickupTrigger がカメラ、移動、接触通知を扱う。
- DungeonTitle と DungeonRun は [設定・遷移](Shared/Options.cs.inc) と [保存処理](Shared/Storage.cs.inc) を共有する。攻略中の [画面表示](Shared/RunUi.cs.inc) は DungeonRun だけに挿入する。移行後は Assets/Source 内の C# を直接編集できる。
- DungeonEnemy、DungeonFeature、DungeonPickup は GetScript<DungeonRun> でプレイヤーに接続する。攻撃、鍵、罠、討伐、取得の処理はゲーム専用の C++ を使わない。

## 保存と既存データ

製品は LocalAppData 配下の CueSaves、Play は CuePlaySaves、検証は CueValidationSaves のプロジェクト ID 別フォルダーに保存する。通常のスロット 0 が攻略、1 が音量。DUNGEON_EXHIBITION=1 のときは 2 と 3 を使用する。旧版の campaign.txt（形式 1 と 2）と audio.txt は同じテキスト形式で、旧 SDK と自動共有しない。既存データを引き継ぐときはゲームを閉じた状態で下記を実行する。既存スロットは上書きしない。

~~~powershell
& "$tool/Examples/Dungeon/ImportSave.ps1" -Project "$work/After/Dungeon.cueproj" -Domain Play
~~~

## 実行の確認

1. タイトルで設定を変え、新規開始と既存セーブからの再開を別々に確認する。
2. 剣の購入と装備、拠点からの出発、攻撃と防御、扉の解錠と罠の間隔を確認する。
3. 番人の討伐とアイテム回収が一度ずつ反映され、敗北後に再挑戦すると復元されることを確認する。
4. 部品を持って帰還し、報酬が一度だけ付与され、次の章とタイトルからの再開先が一致することを確認する。
