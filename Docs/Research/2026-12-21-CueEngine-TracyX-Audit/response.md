# CueEngine・CueEditor・TracyX の横断調査への対応

2026年12月21日　Windows x64　[変更前の調査](README.md) ｜ [変更後の試験結果](checks-after.csv)

[調査時の52件](findings.md)を対象とする。IDは変更前の記述に対応する。「警告」は未対応の機能と条件を利用者に伝える対応、「一部対応」は実装した範囲と制約が両方ある項目。「診断」は停止の原因を追うために加えた記録を示す。

## 設定場所と移行上の注意

- Editorの環境設定にあるグラフィックスで、製品の保存済み描画設定のプレビューとGPU Hi-Zの予算を操作できる。Hi-Zの予算はEditorの編集中に有効。
- ビルド設定の「リソース予算」でCPUキャッシュ、保留件数、Shadow Atlas、転送用と再利用の予算を設定できる。GPUテクスチャ予算は従来の欄に残した。転送の0は自動計算で、CPUキャッシュと再利用の0は無効を示す。
- 新しい予算を既定値から変えるとAppBuildSettings.cueappsettingsはv8になる。旧Editorと新Editorを混在させる場合は、古いビルド環境がv8を読み込めない点に注意する。
- 対応していない組み合わせは、操作箇所、Editorのステータス、GameScriptまたはSceneRendererの警告を確認する。失敗後に安全な状態を保証できない場合はエラーを返す。

## 検証

- CueEngine は `pwsh -NoProfile -File scripts/codex_build.ps1` でDebugビルド成功。選択した回帰試験118件に合格。別実行の `Cue.Project.GameAppCMake` も合格した。新しいv8設定の転送・再利用・影の値がF5用と配布用で一致することを検査した。
- 初回の回帰試験でBuild設定の照明欄が見切れる問題と、新規Sceneの初回保存を外部変更扱いする問題を検出した。パネル配置と保存基準を修正し再検証した。CSVには同じ試験の最終結果を記載した。
- RTX 3060でSceneRenderer、SpotLight、Weather、Particles、Alpha Mask、Skeletal Animationの6モードに合格。ProjectSwitchも `--hardware` で単一スレッドとWorker使用の両方で成功した。実GPU試験は各変更を含むビルドでの直接実行。最終の説明文・警告文調整後にはEditor関連の8試験を再実行した。
- TracyXはViewerのReleaseビルド成功。DebugのTracyXCoreTests、TracyXLiveFrameBridgeTestsが合格した。
- Debug の WARP で SpotLight と ProjectSwitch の時間切れを解消。下記の再試験では GPU ベース検証を有効にしたまま、両試験の制限時間を維持した。追加で WARP の総合描画、複合材質、AlphaMask も検証した。
- 全テストの完走、Editorの全操作の手動確認、TracyX Viewerでの実際の再接続・PIX添付、物理の高負荷限界、長時間のDevice Lost再現は未確認。性能改善量は測定していない。


## WARP の時間切れの追跡

SpotLight は最初の描画の送信中に 240 秒、ProjectSwitch は 300 秒で時間切れになった。SpotLight では CDB で複数回スタックを採取した。送信元は `DX12GpuCommandQueue::submit` 内で D3D12 の検証処理が Fence を待ち、WARP のスレッドでは `PixelJITProcessor::InitializeJIT` 以下の最適化処理に CPU 時間が積み上がっていた。ProjectSwitch でも D3D12 の検証と WARP の処理が重なっていた。

| Debug x64 での条件 | SpotLight | ProjectSwitch |
|---|---:|---:|
| 修正前、GPU ベース検証あり | 240 秒で打ち切り | 300 秒で打ち切り |
| 原因切り分け用、修正前のシェーダーで GPU ベース検証だけ無効 | 15.10 秒 | 147.46 秒 |
| 修正後、GPU ベース検証あり、CTest 1 回目 | 18.78 秒 | 223.17 秒 |
| 最終ビルド、GPU ベース検証あり、CTest 2 回目 | 25.28 秒 | 228.27 秒 |

対照試験の検証無効化は診断専用。実行時間は同時実行の負荷も含み、表は制限時間内に完了するかの確認に用いた。初回の修正では WARP の Classic／Forward で既定材質だけを使う Lit 表示に限り、デカールが無効なら材質テクスチャを参照しない Pixel Shader を選択する。影の有無はフレームごとに判定する。1 回目の最初のフレームの送信は 7.623 秒で始まり、8.346 秒で完了した。

- `Cue.Renderer.DX12.SpotLight` は 2 つの View で光源の向き、範囲、影の切り替えを画素で検査する。
- `Cue.Editor.ProjectSwitch` は単一スレッドと Worker 有効の両方で切り替え、保存、破棄、チェックアウトを検査する。
- 製品用シェーダー 94 種を Debug と Release で確認した。Debug で製品 App のパッケージ試験 `Cue.Project.GameAppCMake` も再実行し、287.33 秒で合格した。追加した 8 種は影、モーション出力、テクスチャ枠数の組み合わせ。DXIL の `SampleGrad` 命令は各専用版で 0、対応する通常版で 18。Debug 用の事前生成でも専用版に限り、実行時と同じくデバッグ情報を残して最適化する。最適化なしではモーション出力を含む 4 種で未使用の PBR 分岐に未定義値が残り、DXIL 検証が失敗した。
- 既存の `ps_main`、`ps_without_shadows`、`ps_opaque` 計 12 種は、修正前後の DXC `-O3` 出力で命令の並びに差があり、命令種別ごとの件数は一致した。実 GPU は RTX 3060 で SpotLight、Alpha Mask、SceneRenderer に合格した。

## WARP の総合描画と複合材質

Debug x64 の Microsoft Basic Render Driver で GPU ベース検証を有効にし、各描画試験の制限を 240 秒、ProjectSwitch の制限を 300 秒に保った。時間はシェーダー生成や読戻しを含む。並行実行時の負荷もあるため、フレーム性能の比較には使わない。

| 試験 | 結果 | 確認した内容 |
|---|---|---|
| SceneRenderer | 92.98 秒 | 異なる材質の同時描画、テクスチャの差し替え、常駐データと複数 View |
| SpotLight | 22.97 秒 | 方向・範囲・影の切り替え |
| AlphaMask | 93.45 秒 | 切り抜きと影、半透明の合成順 |
| PostProcess | 155.34 秒 | Forward と Deferred、法線、AO、異方性、Clear Coat、Sheen、発光、SSR、Bloom、縮小時の画面端 |
| ProjectSwitch | 196.77 秒 | 単一スレッドと Worker 有効時の切り替え、保存、破棄、チェックアウト |

総合試験は赤と緑の材質を描くフレーム 8 の送信中に 240.11 秒で時間切れになった。呼び出しスタックは `DX12GpuCommandQueue::submit` 内で D3D12 の検証処理を通っていた。影と既定材質だけを分離しても、通常の材質で WARP が初回に処理する Pixel Shader が大きかった。表示モードを一部共通化した中間版でも PostProcess のフレーム 73 で制限に達した。

WARP では描画候補の材質、影、デカール、フィルター、View の表示モードを毎フレーム確認する。Trilinear の通常表示では他のサンプラーと診断分岐を除き、材質診断では不要な照明計算を省く。深度・遮蔽・速度の表示は後段が参照する情報を維持する。総合試験のフレーム 8 は 5.902 秒で送信を開始し、9.439 秒で完了した。製品用シェーダーは 26 種を追加し、全 120 種の Cook を Debug と Release で確認した。この時点で未検証だったフィルターと診断表示の組み合わせは次節で検証した。

時間切れ解消後、PostProcess のフレーム 137 で右下の画素に差が出た。出力 81×57、内部解像度 75％ の場合、Bloom の各段に未描画の余白が残る。線形補間の隣接画素に未定義値が残らないよう、余白が生じる段だけ描画前に初期化した。両 View の比較に加えて既知の背景色も検査し、WARP と RTX 3060 で合格した。

## WARP の材質フィルターと診断表示

Debug x64 の Microsoft Basic Render Driver で、GPU ベース検証を維持して実行した。修正前は `--vrs` のフレーム 5 で Point に切り替えると 240.24 秒、`--debug-views` のフレーム 9 で Meshlet ID を表示すると 240.34 秒で打ち切りとなった。途中版でも、複合材質の Mesh Shader 描画は最初のフレームで 240.09 秒に達した。

- WARP では材質用の 6 つのサンプラーを一度だけ作る。フレームで指定した 1 枠を SRV と同時に設定し、環境マップ用の固定サンプラーは維持する。通常表示、直接光と間接光、材質診断を分け、影が無効なフレームでは不要な影の参照を省いた。
- Modern の Mip 表示は `GetDimensions` を含む経路で画素の読み戻しに失敗し、試験終了時に制限時間を超えた。テクスチャの寸法と Mip 数を登録時に GPU の材質レコードへ渡すようにした。レコードは 120 から 128 バイトになった。同一 ID のテクスチャを 16×16 の 1 段から 64×32 の 4 段へ変更し、元に戻す試験も追加した。
- Mesh Shader の View 寸法とカリングフラグを 1 DWORD にまとめた。追加した Sampler Table を含めて Root Signature は 64 DWORD 以内に収まる。

[フィルター別の結果](warp-filter-views.csv)は Trilinear、Point、異方性 2・4・8・16 倍の 6 通り。Classic／Forward は VS と MS それぞれ 25 表示、Classic／Deferred と Modern／Deferred はそれぞれ 26 表示を対象にした。全 612 通りのうち 24 通りが通常表示、588 通りが診断表示。Forward に存在しない GBuffer は対象外とした。

| CTest | 秒 | 検証内容 |
|---|---:|---|
| FilterViews | 125.21 | Classic の VS で Forward と Deferred を切り替える 306 通り |
| FilterMesh | 115.92 | Classic／Forward の Mesh Shader 150 通り |
| FilterModern | 43.93 | Modern／Deferred 156 通り |
| ShadingRate | 19.16 | 両 View の VRS、Point と異方性の切り替え、既定値への復帰 |
| DebugViews | 76.12 | Meshlet ID、面の重なり、GBuffer、デカール、移動量、選択と履歴 |

64×64 の静的な Cube に縞模様のテクスチャと発光、異方性、Clear Coat、Sheen を設定した。赤は発光、緑は直接光、青は間接光に分離した。Scene View の代表画素は各チャンネルの許容差を 2 とし、Game View はフィルターごとの通常表示と診断切り替え後の全画素を照合した。Point と Trilinear で補間結果が異なることも確認した。異方性の各倍率で必ず画質差が出ることや、影・半透明・スキニングの全組み合わせは検査していない。

`ctest --test-dir out/build/windows-vs2026 -C Debug -j 2 -R "^Cue[.]Renderer[.]DX12[.](ShadingRate|DebugViews|FilterViews|FilterMesh|FilterModern)$"` で再実行できる。各試験の制限は 240 秒。時間はビルド直後の並行負荷、初回のシェーダー処理、画素の読み戻しを含む。RTX 3060 でも `--debug-views-hardware` が 109.92 秒で完了した。製品用シェーダーは Debug と Release の両方で 150 種の Cook を確認した。

同じ Debug ビルドで次の回帰試験にも合格した。ProjectSwitch の制限時間は 300 秒、描画試験は 240 秒のままとした。

| 試験 | 秒 | 検証内容 |
|---|---:|---|
| SceneRenderer | 84.87 | 総合描画と複数材質 |
| SpotLight | 20.81 | 照明と影 |
| GpuOcclusionCells | 23.58 | 2段階のMeshlet遮蔽判定と両Viewの画像一致 |
| PostProcess | 100.23 | 複合材質・Bloom・縮小描画の回帰検証 |
| ProjectSwitch | 267.17 | Worker無効と有効の両方で切り替え・保存・破棄・チェックアウト |

## CueEditorと保存

|調査ID|対応|変更点と制約|
|---|---|---|
|[E01](findings.md#e01)|修正|Effectだけの変更でも終了・文書切替・Buildの確認対象に含める。保存失敗時に操作を続行しない。|
|[E02](findings.md#e02)|修正|Git切替時にEffectの下書きと選択状態をリセットし、切替先に旧データを書かない。|
|[E03](findings.md#e03)|保護|Scene・Prefab・Effectの基準と保存直前の内容を照合する。初回保存前の同名ファイル出現も検査する。照合から置換までをOS横断で排他する仕組みはない。|
|[E04](findings.md#e04)|保護|未知の版、破損、外部変更を検出したApp設定を既定値で書き換えない。|
|[E05](findings.md#e05)|修正|アニメーション速度のドラッグを1操作としてUndoに記録する。|
|[E06](findings.md#e06)|一部対応|SceneとPrefabの復旧用コピーを文書・編集セッション別に管理して選択できる。3秒ごとの処理で編集途中は保留する。EffectとInput Managerは自動復旧の対象外と明示する。|
|[E07](findings.md#e07)|一部対応|グラフィックスに製品の保存済み描画設定のプレビューと差異表示を追加した。照明・LOD・Vignette・Post Process等を両Viewに反映する。起動時の影・バッファ確保はプレビュー対象外と明示する。|
|[E08](findings.md#e08)|警告|Wireframeでは共有経路の都合でGame ViewでもMesh Shader・DXR・VRSが無効になることを表示する。両Viewを独立して切り替える機能は未実装。|

## ゲーム実行・Scene・Script・物理

|調査ID|対応|変更点と制約|
|---|---|---|
|[G01](findings.md#g01)|修正|プロパティ検証時の入力拒否でPlayを終了させない。Setterが変更を開始した後の失敗は安全に継続できないため失敗扱いを維持する。|
|[G02](findings.md#g02)|修正|SceneとScriptのUIを合算し、空き枠を超える分を省略して警告する。合計80件で検査する。|
|[G03](findings.md#g03)|修正|表示設定の確認UIに専用の枠を確保し、ゲーム側の末尾のWidgetを押し出さない。|
|[G04](findings.md#g04)|修正|表示専用ラベルが下のボタンのクリックを遮らないようにする。|
|[G05](findings.md#g05)|一部対応|起動Scene解放後の環境光を引き継ぐ。追加SceneのSkybox・IBL切替やScene単位の音源制御は未対応で、該当時に警告する。|
|[G06](findings.md#g06)|警告|追加Scene・Prefabを読み込んだときにPlay Inspectorの操作範囲を通知する。世代付きの複数Instance編集は未実装。|
|[G07](findings.md#g07)|修正|最後のObjectが消えたPrefabの参照と要求枠を回収する。|
|[G08](findings.md#g08)|修正|追加読み込みの対象にEffectとUIの参照Textureを含める。|
|[G09](findings.md#g09)|改善|Script照合の定常時に重複する走査を減らす。Script数別の速度比較は未実施。|
|[G10](findings.md#g10)|保護|Clip番号が不正な場合に警告し、再生先は先頭に戻し、無効な遷移元とのブレンドを省略する。|
|[G11](findings.md#g11)|一部対応|手動の単発再生終了後に現在の移動速度に応じたループへ戻す。長さを解決できない場合は警告する。|
|[G12](findings.md#g12)|一部対応|PhysicsSettingsで容量と反復数を検証し、他のWorker数を考慮して物理の並列数を抑える。縮退・容量超過を通知する。全設定をEditorで編集できるわけではない。|
|[G13](findings.md#g13)|改善|製品とPlayの更新条件・Tickの丸め方を共通化した。実行中の任意のスレッド構成変更は対象外。|

## レンダリングとGPU

|調査ID|対応|変更点と制約|
|---|---|---|
|[R01](findings.md#r01)|保護|合計予算から外れる発生器を省き、処理できた発生器は残す。超過件数を警告する。|
|[R02](findings.md#r02)|警告|スキン変形非対応の経路と変形したモデルの影の未対応を別々に通知する。未対応の描画経路は追加していない。|
|[R03](findings.md#r03)|改善|IBLの適用条件をスキン判定から分離し、使用できない経路では対応条件を通知する。|
|[R04](findings.md#r04)|改善|スキン・半透明が混在しても静的な候補はGPUに保持し、姿勢とソート中心を更新する。時間短縮の実測は未実施。|
|[R05](findings.md#r05)|一部対応|製品ビルド設定でShadow Atlas確保を無効にすると1ピクセルの代替深度を使う。影・雨の遮蔽・Atlas表示の要求時は警告する。毎フレームの自動再確保はしない。|
|[R06](findings.md#r06)|一部対応|EditorでGPU Hi-Zの遮蔽源数・三角形数・最小投影半径を調整できる。Dispatch上限超過時は警告して拒否する。分割実行は未実装。|
|[R07](findings.md#r07)|改善|製品ビルド設定で転送一時メモリとバッファ再利用予算を指定できる。起動時に反映する。|
|[R08](findings.md#r08)|改善|空と霧の寸法定義をCPUとHLSLで共有する。低品質では各軸を半分にし、切替時に履歴を無効化する。最大確保容量は維持する。|
|[R09](findings.md#r09)|診断|長時間のGPU待ちで進捗とDevice Lostを検査する。待機時間だけを根拠に使用中のGPU資源を解放しない。|
|[R10](findings.md#r10)|対応|進捗記録を維持し、WARP で材質と表示モードに応じてシェーダーを分離。総合描画・複合材質・AlphaMask・SpotLight・ProjectSwitch を検査した。|

## アセットと製品ビルド

|調査ID|対応|変更点と制約|
|---|---|---|
|[A01](findings.md#a01)|保護|WAVの上限16 MiBを取り込み、Cook、読み込み、再生側でそろえた。長い音源ではOgg Vorbisの利用を案内する。|
|[A02](findings.md#a02)|改善|CPUキャッシュと保留件数を製品設定から起動設定に渡す。既定は64 MiBと256件。キャッシュは0で無効、保留は1〜4,096件。|
|[A03](findings.md#a03)|一部対応|OBJの単体取り込みで入力サイズを確認し、単体とSceneの予算超過を区別する。スキンモデルの自動分割は未対応と表示する。|

## モジュール境界と重複

|調査ID|対応|変更点と制約|
|---|---|---|
|[B01](findings.md#b01)|整理|RHIの公開転送型をRenderDataのMeshUploadViewへ移した。所有データの寿命は引き続き呼び出し側が保証する。|
|[B02](findings.md#b02)|整理|資産ID・スロットの検証を小さなヘッダに抽出し、ComponentからAssetCatalog全体への依存を除いた。|
|[B03](findings.md#b03)|整理|製品ビルドのファイル処理のWindows実装を分離した。未対応OSでは失敗理由を返す。|
|[B04](findings.md#b04)|整理|PhysicsとScriptRuntimeの計測をCue.Profiler.Zonesに集約した。TracyXの依存は開発構成で切り替える。|
|[B05](findings.md#b05)|整理|BuildとIDEのWindowsハンドル所有をUniqueKernelHandleに共通化した。|
|[B06](findings.md#b06)|整理|JSON文字列出力のエスケープ処理をFoundationに集約した。|
|[B07](findings.md#b07)|一部対応|同じ設定ファイルv1〜v8と未知のv9をC++とCMakeに渡す互換試験を追加した。両パーサーは引き続き別実装。|
|[B08](findings.md#b08)|一部対応|変更範囲の寿命管理・エラー処理を中心に単文の制御構文へ波括弧を追加した。全リポジトリの既存候補に対する一括整形は行っていない。|

## TracyX

|調査ID|対応|変更点と制約|
|---|---|---|
|[T01](findings.md#t01)|修正|欠測およびゼロを分母にする比較をN/Aとして扱い、改善率と区別した。|
|[T02](findings.md#t02)|修正|Liveの取得元が再起動した場合はQPC起点を使って読み取り位置と選択をリセットする。|
|[T03](findings.md#t03)|保護|LiveではPIX添付を無効化し、保存済みのセッションを開くように案内する。|
|[T04](findings.md#t04)|改善|Viewerに4,096〜1,000,000件のLive履歴設定を追加し、差分取得と古いイベントの回収を行う。|
|[T05](findings.md#t05)|修正|Scene.RayPrepareを共有処理に分類し、Scene Viewだけに計上しない。|
|[T06](findings.md#t06)|修正|時計変換の残差未算出と実測の0を区別する。|
|[T07](findings.md#t07)|修正|比較の系列・SwapChain・GPU Queueを選択し、無関係な測定を混ぜない。|
|[T08](findings.md#t08)|改善|表示レーンを絞ってからイベントをページ単位で表示する。|
|[T09](findings.md#t09)|整理|比較・Zone検索・Frame統計の対数目盛を共通化した。|
|[T10](findings.md#t10)|警告|CueFrameTrace.hppの欠落・Git未追跡を構成時に診断する。現ファイルは未追跡のため、配布前にGit管理へ含める必要がある。|
