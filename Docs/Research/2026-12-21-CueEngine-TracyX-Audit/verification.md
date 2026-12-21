# 試験記録と再確認の方法

[調査概要](README.md) ｜ [登録テストと実行結果](tests.csv) ｜ [指摘一覧](findings.md)

調査日は2026年12月21日。Windows x64。CueEngineは既存の `out/build/windows-vs2026` のDebug実行ファイルを使用した。CMakeキャッシュでは `CUE_ENABLE_TRACYX=ON`。ソースやビルド定義は変更していない。全体の再ビルドは行っておらず、各バイナリが未コミット差分の全行と一致することは保証していない。

## CueEngine

|対象|結果|範囲|
|---|---|---|
|Debug・選択した94件|94件合格、計20.75秒|Foundation、ECS、World、Script、物理、Animation、Assets、Editor、Platform、Hardware、RHI、FrameGraphなど。個々の名称はCSV参照|
|DX12.Depth|合格、0.70秒|既存のDebugテスト|
|DX12.SceneRenderer|240.09秒で時間切れ|既定のWARPによる総合試験|
|DX12.SpotLight|240.09秒で時間切れ|同じテスト実行ファイルの個別モード|
|DX12.PointLightShadow|中断|上記の時間切れが続いたため、この試験の途中で同じバッチを停止。失敗とは判定していない|
|別実行したDX12の16件|16件合格、計16.08秒|MeshPool、Backend、RenderDevice、RayScene、PipelineManager、Descriptor、View、Queue、Command、Resource、Placed、FrameGraph|
|SceneRenderer・ハードウェア指定|終了コード0、66.65秒|出力で NVIDIA GeForce RTX 3060 を確認|
|SpotLight・ハードウェア指定|終了コード0、15.98秒|出力で NVIDIA GeForce RTX 3060 を確認|

CTest登録176件のうち、合格111件、時間切れ2件、中断1件、未実行62件。ハードウェア指定の2回は登録テストとは別集計。試験時間には初期化やほかの試験の影響を含むため、描画の性能比較には使用しない。

[制限時間の定義](../../../Engine/Tests/CMakeLists.txt#L219)は240秒。総合試験には[描画完了待ち](../../../Engine/Tests/Renderer/DX12SceneRendererTests.cpp#L3041)、[転送を意図的に止めるケース](../../../Engine/Tests/Renderer/DX12SceneRendererTests.cpp#L3837)、多数のMaterialやLightの検証が同居する。今回のログには最終完了段階が残らず、初期化・計算負荷・待ちのどこに時間がかかったかは未確定。実GPUの合格はWARPでの完了を保証しない。製品Appの停止や特定のFenceの不具合と結びつける根拠もない。

### 切り分けに使った条件

既存Debugでの再確認例。全バッチを繰り返す前に、進捗と最終完了点が分かる状態にすることを推奨する。

```powershell
ctest --test-dir out/build/windows-vs2026 -C Debug --output-on-failure -R '^Cue\.Renderer\.DX12\.(SceneRenderer|SpotLight)$'
Push-Location out/build/windows-vs2026/Engine/Tests
try {
    & .\Debug\CueDX12SceneRendererTests.exe --scene-renderer-hardware
    & .\Debug\CueDX12SceneRendererTests.exe --spotlight-hardware
}
finally {
    Pop-Location
}
```

## WAVサイズ境界の追加検証

[Windows用デコーダー](../../../Engine/Source/Audio/Windows/Private/AudioDecode.cpp#L89)を作業用の独立したDebug実行ファイルに組み込んだ。RIFFヘッダ44 B、48,000 Hz、ステレオ、16 bitの無音PCMをメモリ上に用意。読み込みコールバックを与えて `cue::audio::decode_wave` を呼び、結果と読み込み回数を記録した。

|ヘッダ込みのバイト数|読込回数|結果|
|---:|---:|---|
|16,777,216|1|成功|
|16,777,220|0|Audio.wave.size|
|17,280,044（90秒）|0|Audio.wave.size|

[Catalog](../../../Engine/Source/Assets/Private/AssetCatalog.cpp#L440)と[Pack](../../../Engine/Source/Assets/Private/AssetPack.cpp#L49)のサイズ上限はコード照合。WAVの上限超過がWindowsで拒否される点のみ実行で再現した。Editorでの取込、実際のCook、起動、再生音はこの試験に含まない。

## TracyX

ローカルの `TracyX/tracyx` を別ビルドディレクトリで構成。Visual Studio 18 2026、x64、Debug、`TRACYX_BUILD_PROBES=OFF`。TracyXCoreTests と TracyXLiveFrameBridgeTests をビルドし、CTestで2件とも合格、計0.89秒。Viewer全体、PIX、ETWによる新規捕捉、Live再接続は未実行。

### 比較後の標本が空のケース

このDebug版TracyXCoreに小さな呼出元をリンクして[CompareSessions](../../../../TracyX/tracyx/src/Comparison.cpp#L85)を実行。before／afterの各イベントはSessionのプロセスに合わせ、`PresentMon`、`Present`、`Displayed` と `displayIntervalNs` を指定。所要時間の実測ではなく、既知の標本を与える計算テスト。

|比較前|比較後|返されたp95変化率|返されたp99変化率|Present欠測の警告|
|---|---|---:|---:|---|
|16 ms × 100件|0件|−100%|−100%|あり|
|16 ms × 100件|12 ms × 100件|−25%|−25%|なし|

警告は生成される。数値を無効とする表現がなく、[表示側](../../../../TracyX/profiler/src/tracyx/TracyXPanel.cpp#L1010)がそのまま描画できる。変更後が0件なら改善率は計算できない。Viewerの画面操作は行っていない。

## 調査範囲の限界

- Editorの保存競合、外部変更、ブランチ切替、Play中の異常な入力や大量配置は、既存の実プロジェクトを壊さないようコード経路の確認に留めた。変更前後のデータを意図的に競合させる試験は使い捨てのプロジェクトで行う。
- 全構成のビルド、全GPU・ドライバー、長時間の使用、未接続デバイス、ツール配布・更新、製品Appの全画面目視、既存作品の回帰は未確認。性能の優劣や障害の発生頻度は判断していない。
- [指摘詳細](findings.md)の確認手順はテスト案。試験の合格は、個々の境界値や指摘の不存在を証明するものではない。
