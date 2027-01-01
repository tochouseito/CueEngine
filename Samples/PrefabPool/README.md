# PrefabPool

同じ Prefab を二つの位置へ貸し出す CueRuntime のサンプルです。Script ABI 39 以降の SDK を使います。

1. CueEditor で `PrefabPool.cueproj` を開き、Build Scripts を実行します。
2. 起動 Scene の `Spawner` を選択します。Inspector の Scripts → Prefab Pool で
   `Pod.cueprefab`、Initial capacity 1、Growth 1、Max capacity 2 を確認します。
3. Play すると最初の個体が左に現れ、空きがないため次の更新境界で 1 個増設され、右にも現れます。
   上限に達した後の取得は無効な GameObject を返します。
4. 30 回の更新後に左だけを返却し、再取得した個体を少し上に移動します。
   右の位置は変わりません。ログには `Pool exhausted`、`Pool expired`、`Pool reused` が順に出ます。

このサンプルでは必ず 2 個以上を使用します。固定 2 個を試す場合は初期数 2、増設数 0、上限 2 とします。
初期数を上限より小さくするときは、増設数を 1 以上にしてください。
保存されるのは Prefab 参照と三つの数値です。プールは Scene を開くたびに新しく作られます。

[サンプルコード](Source/PodSpawner.cs) · [Script API](../../Engine/Source/CueRuntime/Compiler/EngineApi.md)

## 自動確認

このプロジェクトを選んで Debug で `CueScriptPlayTests` と `Cue.GameAppPackage` をビルドします。
CTest の `Cue.Script.PrefabPool` は PlayHost の描画用 Snapshot を確認します。
製品 App はリポジトリルートで次のコマンドを実行すると、180 フレームでの描画数と左の個体の移動を確認できます。

```powershell
pwsh -NoProfile -File Engine/Tests/Script/VerifyPrefabPool.ps1 -App Samples/PrefabPool/Build/Windows/x64/Debug/App
```
