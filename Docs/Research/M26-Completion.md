# M26 制作機能の統合と検証

2026-12-27 に Windows x64 で確認した。対象は #277〜#280、#282〜#294。各項目の実装と検証範囲を記録する。GitHub の状態や配布済み Preview の機能一覧ではない。

## 試す手順

[サンプルの手順](../../Samples/README.md) に沿って書き込み可能な場所にプロジェクトをコピーする。SDK を変更した場合は同じ SDK で Script と App を作り直す。最初は GameUI、Locomotion、Navigation の順に開くと画面上で変化を確認しやすい。

| Issue | 制作・実行時に使える機能 | 確認した範囲 |
|---|---|---|
| [#277](M26-03-Mcp-Inventory.md) | MCP でのビルド、テスト、ログ取得と Editor の参照・操作権限の分離 | MCP 試験 16 件。Windows で進捗ファイル更新が一時的に拒否された場合だけ再試行 |
| [#278](M26-04-CueRuntime.md) | Memory と基礎型を CueRuntime 側で管理し、Engine はその固定版を利用 | 単独ビルドの試験とコンパイラーの正常 6 件、診断 25 件、異常時の既存出力保護 |
| [#279](M26-05-Cpu-Memory.md) | CPU 用途別の予算、使用量、再利用ページの回収 | 予算超過と復旧、Play 停止後の回収。既存の TracyX 比較は同一負荷での直接確保とプールの比較。プロセス全体の新旧比較は含まない |
| [#280](M26-06-Reflection.md) | 型・プロパティの登録、Inspector と保存の共通処理 | 数値、列挙、Object・Asset 参照、既定値、スキーマ検証、ReflectionPlay |
| [#282](M26-08-GameUI.md)・#293 | UI の階層、アンカー、文字組み、選択、入力の消費、プレイヤー別の操作設定 | 16対9、4対3、9対16 の Play と製品画面。2人分の設定分離と破損時の処理は Session と保存試験 |
| #283 | マテリアルのグラフ、接続診断、適用とプレビュー解除 | 下記の同一画素試験、Editor UI、キャッシュの復元 |
| #284 | 依存関係の索引、変更理由の出力、差分 Cook | FBX 再取り込み、無変更、テクスチャ変更、依存欠落、クリーン Cook との一致 |
| [#285](M26-11-AnimationEditor.md) | 速度に基づく遷移、1次元ブレンド、位相同期 | Play と Debug Play の姿勢、製品 App の増速・減速時の描画 |
| [#286](M26-12-Audio.md) | X3DAudio の方向と減衰、Listener、Mixer | Play、Debug Play、製品 App の左右出力と消音 |
| [#287](M26-13-Navigation.md) | Recast、Detour、DetourCrowd、DetourTileCache による歩行領域、移動、動的障害物 | 経路遮断、再探索、到達不能、迂回後の到着 |
| [#288](../../Website/docs/production.md) | 導入手順と SDK 同梱のサンプル6本 | ローカル署名、Hub 導入処理、プロジェクト生成、Windows 製品 App のビルド・起動 |
| [#289・#290](M26-02-Multiscene.md) | 追加 Scene ごとの選択とプロパティ変更、環境の選択と破棄 | 同じ Scene の2実体、古い操作の拒否、昼と夜の切り替え、最後の Scene 破棄 |
| [#291](../../Samples/TriggerCrossing) | 高速で通り抜けた Trigger の進入・退出を有効化 | 複数の対象、レイヤー、重複防止、製品 App での通過結果 |
| [#292](M26-02d-ScriptVisuals.md) | ライト、線、Material Slot、Model の個別更新 | 2 Slot、差し替え、対象破棄。描画公開の失敗は試験用コールバックで再現 |
| [#294](../../Engine/Tests/Script/SceneLifecycle) | Effect の非同期差し替え、再生ごとの終了理由 | Prefab・追加 Scene での取消、差し替え、完了、破棄の順序。Cook 側でも Effect 参照を許可 |

## マテリアルとアセット

Locomotion の Marker.cuemat を開く。グラフ上で入力とテクスチャを結び、右クリックで接続の編集を行う。Base Color と Emission は sRGB、Metallic/Roughness、Normal、AO、Anisotropy、Coat Normal はリニアのテクスチャを使う。プレビュー後に「適用」で保存する。未適用の変更は通常 Play、Debug Play で製品に持ち込まない。現在のグラフはこの7系統の入力を対象とする。

`Cue.Renderer.DX12.AlphaMask` で透明部分のある 2×2 のテクスチャと Masked 材質を使用した。未保存のプレビュー、保存後の Play 用読込、製品用 DDS の Cook と読込から同じモデル、カメラ、照明の2視点を WARP で描き、画素の一致を確認した。3つの実ウィンドウを撮影した比較ではない。

`AssetDatabase.db` は SQLite による再生成可能な制作時キャッシュ。`AssetCookReport.tsv` の source、settings、dependency、unchanged で変更理由を追える。依存先を削除した場合は診断を確認して参照を修復する。出力済みの Pack の内容も照合する。製品のアセット読込に SQLite は必要ない。

## 追加 Scene と Effect の再現手順

[検証プロジェクト](../../Engine/Tests/Script/SceneLifecycle/M26SceneCheck.cueproj) を作業用にコピーして Development の Script をビルドする。以下はエンジンのルートから実行する例。環境変数は今回使う SDK と検証プロジェクトのルートを指す。

```powershell
$probe = Resolve-Path 'out/build/windows-vs2026/Engine/Tests/Debug/CueScriptPlayTests.exe'
$hostExe = Join-Path $env:CUE_TEST_SDK 'Bin/Editor/CuePlayHost.exe'
$project = $env:CUE_TEST_SCENE
& $probe --scene-lifecycle $hostExe (Join-Path $project 'Build/Windows/x64/Development/Runtime/M26SceneCheckGame.dll') (Join-Path $project 'Content/Scenes/Start.cuescene')
```

テスト用デバッガー付きの Debug Play も同じ試験で起動する。製品版では Start を起動 Scene にしてビルドする。先読みを取り消し、Prefab と追加 Scene で Effect の終了通知を確認する。起動 Scene の破棄で夜空へ切り替わり、最後の Scene を破棄するとカメラのない既定背景に戻る。起動 Scene ではモデル差し替えを取り消して再要求し、反映後に Slot 0 を白で上書きする。Prefab を破棄すると元の材質に戻る。Windows App の記録では Cancelled → Replaced → Completed が3組、各実体の終了で SceneDestroyed が1回ずつ、計3回になった。

## 配布検証の条件

ローカルの作業ツリーから生成した Windows x64 SDK を一時鍵で署名して検証した。バージョン表記は 0.1.0-preview.60 のまま。GitHub の公開物とは区別する。CueHub の導入処理と検証用の独立した格納先を使用した。同じ SDK を利用しているプロセスが残る場合は先に終了する。

RotateCube、GameUI、Locomotion、SpatialAudio、Navigation、TriggerCrossing の6本を検証。Locomotion の試験用ネイティブ部への依存をなくし、同梱の C# だけで速度変化を生成するようにした。製品 App は Windows x64 Development で確認した。マシンを替えた導入、Visual Studio 実機への再アタッチ、物理 GPU の強制切断、全テストの実行は今回の対象に含めていない。

## 検証結果の読み方

- 変更箇所を中心に Windows x64 Debug の CTest を重複なしで48件確認した。通常の43件と追加試験14件の重複を除いた47件に、WARP の AlphaMask を加えた数である。
- Editor の修正後に確認した9件のうち MemoryPlay は並行作業中に1回停止待ちで失敗した。別途、ビルドが終わった後で同じ時間制限のまま単独で2回連続成功した。停止の失敗原因は断定できない。
- ビルド時に発生した LNK1235 は生成済みの EditorHost ライブラリを退避して再生成した。試験中に同じ実行ファイルをリンクする競合もあったため、最終確認はビルドと試験を順に実行した。
- 最終 SDK の導入確認でフォント、ライセンス、Script 用ツール、プロジェクト生成と利用中の保護を検証した。直前の検証 SDK とのファイル差分は Editor、関連ソース・シンボルと導入記録。最終版を使って SceneLifecycle を再ビルドした。サイトはテスト19件と静的ビルドを確認し、公開処理は実行していない。
- このPCの開発用ライブラリは vcpkg で別ディレクトリに生成し、既存ビルドで参照するツリーへ必要ファイルを配置した。既存の vcpkg のパッケージ管理データベースを手動で編集していない。クリーンな再構築ではリポジトリのマニフェストを使用する。
