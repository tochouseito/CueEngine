---
title: 最初のアプリを作る
sidebar_position: 2
---

[CueHub と Engine のインストール](./install.md) が済んだら、空の Project に Cube と CueRuntime の C# スクリプトを追加し、Cube が回るアプリを作ります。CueRuntime に対応した SDK と PowerShell 7.4 以降を使います。

## Project を作る

1. Hub の **プロジェクト** 画面で、右上の **新しいプロジェクト** を押します。
2. 作成ページで使用する Engine、プロジェクト名、アプリ識別名、保存先（親フォルダ）を入力し、**作成** を押します。指定した保存先の下にプロジェクト名のフォルダを新規作成します。保存先が存在しない場合は、途中の階層も含めて自動作成します。実際の作成先は画面に表示されます。テンプレートの選択はありません。
3. 作成した Project を一覧で選び、**Editor で開く** を押します。

## Editor で Cube を追加する

1. Editor で起動シーン `Main` を開きます。**Edit → Add Cube** で Cube を追加します。
2. **Edit → New Script...** で名前を `RotateCube` として作成します。新規プロジェクトでは `Assets/Source/RotateCube.cs` が生成されます。
3. **Script → Open Visual Studio** で `RotateCube.cs` を開き、生成されたクラス内の `Start()` と `Update()` を以下に置き換えます。クラスと `[Script(...)]` はそのまま残します。

```csharp
protected override void Start()
{
    SetMainCamera("Camera");
}

protected override void Update()
{
    Transform.Rotate.Y += 90f * DeltaTime;
}
```

4. **Script → Build Scripts** を実行し、ビルドが終わるまで待ちます。
5. Cube を選び、Inspector の **Add Component → Script** で **RotateCube** を選びます。すでに **Scripts** がある場合は、その中の **Add Script** からも追加できます。
6. **File → Save Scene** で保存します。**Play** を押すと **Game View** で Cube の回転を確認できます。確認後は **Stop** を押します。

Engine Preview 5 以降では、ゲームは別プロセスで実行しながら Editor 内に表示します。ゲームがクラッシュした場合も Play を終了し、編集中の Scene を保持します。以前の Preview では別ウィンドウで表示します。

Play 中も Inspector で Transform と Script の設定を変更できます。これらは実行中の値だけに反映し、**Stop** 後は編集用の Scene に戻ります。Play 中の変更は Scene に保存されません。

デバッグする場合は、停止中に Inspector の **Edit Source** で `RotateCube.cs` を開き、Visual Studio で `Transform.Rotate.Y` を更新する行にブレークポイントを置きます。Editor 上部で **Debug** を選び、**Debug Play** を押します。自動接続後にその行で停止したら、**F9** でブレークポイントを外し、**F5** で続行します。

編集中の Scene View では、右マウスボタンを押しながら **WASD / QE** で移動、右ドラッグで向きを変更、ホイールで前後移動できます。**Scene camera** で Scene の Camera 表示へ戻ります。この操作で Scene に保存した Camera は変更されません。

Play 中の Game View の画像をクリックすると、マウスとキーボードの入力がゲーム側へ届きます。`Input.IsDown(GameKey.W)` でキーの状態を取得できます。入力の実例は [SDK 付属のサンプル](./production.md) の `Samples/RotateCube` で試せます。WASD で移動し、Space でシーンに保存した位置へ戻ります。製品Appではウィンドウにフォーカスがある間、同じ操作が使えます。

:::note 起動シーン

現在の Preview では、製品ビルドには Project の起動シーンが使われます。この手順では新規 Project の起動シーン `Main` を編集します。

:::

## ゲーム用カメラを確認する

`SetMainCamera("Camera")` は起動シーン内で名前が一致するカメラを指定します。
カメラの名前を変更した場合はスクリプト側の名前も合わせて再ビルドしてください。
カメラが存在しない場合も続行するには `TrySetMainCamera("Camera")` を使えます。

## Windows アプリをビルドする

1. **Build → Build Settings...** を開き、**Windows**、**x64**、**Release** を選びます。
2. **Build → Build Game** を押し、完了まで待ちます。失敗した場合は **Build Log** で詳細を確認できます。
3. **Build → Run Game** で生成アプリを開き、追加した Cube が回り続けることを確認します。生成されたアプリは、Project の `Build/Windows/x64/Release/App` にあります。
4. Editor を閉じた後もアプリが動くことを確認し、最後にアプリのウィンドウを閉じます。
