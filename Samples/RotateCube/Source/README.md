# RotateCube Source

[RotateCube.cs](RotateCube.cs) の `Start()` でカメラと初期位置を設定し、`Update()` で移動と回転を処理する。
`ScriptSources.cueide` がシーンの型 ID `sample.RotateCube` と C# ファイル、登録名を結び付ける。
`Edit > New Script...` で新しいスクリプトを作成すると、Editor がこの対応表に追記する。
`Script > Build Scripts` で CueRuntime が C# を検査し、ゲーム用モジュールを生成する。
