# どの固定値を設定に出すか

[調査概要](README.md) ｜ [指摘と根拠](findings.md) ｜ [機械抽出した候補](caps.csv)

上限と既定値、現在の使用量を区別する。実機の対応状況は既存の `HardwareManager` で把握し、互換性や予算を解決した**実効値**を利用者に示す。各システムの所有権や寿命管理を1か所に集める必要はない。

## 制作・実行時に調整するもの

|対象|現在の扱い|提案する管理場所と反映時期|
|---|---|---|
|描画方式・LOD・異方性・反射|Editor用と製品用で保存項目が異なる。[E07](findings.md#e07)|Projectの製品プロファイルとEditor個人の上書きを分ける。Game Viewに製品設定のプレビューと実効値を表示|
|描画経路の組合せ|Wireframe・スキン・IBLの利用条件が別々。[E08](findings.md#e08) [R02](findings.md#r02) [R03](findings.md#r03)|デバイス対応、Graph構成、Viewの要求、対象素材の制約を区別。フレーム境界で反映。非対応理由を表示|
|影|4カスケード、Atlas 4,096×2,560、投影枠はSpot最大64、Point最大16。照明自体の上限とは別。[R05](findings.md#r05)|解像度・距離・優先度を品質設定から選択。再確保時は旧世代のFence完了後に回収|
|霧・空・遮蔽|霧64×36×32、近接ライト32、空64²×6。Hi-Zの遮蔽源数48、半径閾値0.045。[R06](findings.md#r06) [R08](findings.md#r08)|低・標準・高と上級設定。ShaderとCPUの数値を一致させ、寸法変更時だけGraphを再準備|
|物理|Joltの独自ワーカー0～2、更新ステップ1、滑り試行最大3。[G12](findings.md#g12)|ワーカーは端末側の初期化設定、物理ステップと滑りはゲーム側の挙動設定に分ける|
|更新・バッファリング|製品Appの目標FPSは指定可。固定更新60 Hz、1枠、専用ワーカーなし。[G13](findings.md#g13)|固定更新はProjectごと。実行中の枠数変更は同期・所有権の見直し後に許可|
|音声|[BGM 4、SE 28、保留64、ストリーム4,096フレーム×3](../../../Engine/Source/Audio/Windows/Private/WindowsAudioSystem.cpp#L27)|Projectの音声設定で優先度、音声数、混雑時の入替方法を決定。確保数は再初期化時に反映|
|Streaming|CPU 64 MiB、要求256、GPU 256 MiBが既定。GPUのみ同等のビルド設定あり。[A02](findings.md#a02)|CPUとGPUの予算を別に保存。表示時に使用中・回収待ち・再利用に分解|
|復旧・IDE|[復旧記録約3秒](../../../Engine/Source/EditorHost/Private/EditorHost.cpp#L2688)、[IDE待機既定120秒](../../../Engine/Source/EditorIde/Windows/Public/EditorIde/Windows/WindowsIdeService.h#L14)|Editor個人設定。まず未保存の保護範囲を明確にする。IDEは設定構造体に既存の変更口がある|
|TracyX|Agent側の記録保持とViewer側の表示量が独立。再整列間隔約500 ms。[T04](findings.md#t04) [T08](findings.md#t08)|Viewerの表示時間範囲、ライブ履歴、メモリ上限を個人設定。欠落・打切りを明示|

## 変更の前に、超過時の処理と所有者を決めるもの

|領域|対象と現在値|判断|
|---|---|---|
|粒子|[1ファイル32発生器・合計16,384、1発生器4,096](../../../Engine/Source/Assets/Public/Assets/EffectAsset.h#L24)。[Play転送128発生器・16,384粒子](../../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L50)|ファイルと描画合計が違う単位。[R01](findings.md#r01)の超過処理を先に決める|
|ゲームUI|[64件・テキスト256バイト](../../../Engine/Source/RenderData/Public/RenderData/GameUi.h#L10)|日本語の字数とは異なる。動的生成と確認ダイアログの予約、文字切れを扱う|
|光源・線|[点・スポット各16,384、平行16](../../../Engine/Source/RenderData/Public/RenderData/RenderScene.h#L103)、[線4,096](../../../Engine/Source/RenderData/Public/RenderData/RenderLine.h#L21)|照明件数、影を割り当てる件数、デバッグ表示の優先順位を分ける|
|Scene／Prefab|[要求256枠](../../../Engine/Source/GameRuntime/Private/SceneStreaming.cpp#L19)|アセットの保留数が同じ256でも用途が違う。先にInstance解放規約と使用枠表示を整える|
|ECS・World|[型枠256](../../../Engine/Source/ECS/Public/ECS/ECSManager.h#L34)、[遅延Command 1確定4,096件](../../../Engine/Source/Runtime/Public/Runtime/World.h#L404)|型枠は表現に関係。Commandは確定途中での失敗を避けるため事前検証、分割可能な処理だけ分割|
|Jobs・Memory|[未完了Job既定4,096、Worker 0は直列](../../../Engine/Source/Jobs/Public/Jobs/JobSystem.h#L62)、[PagePoolに上限と保持量の指定口](../../../Engine/Source/Memory/Public/Memory/PagePool.h#L23)|既にプログラムから設定可能。利用者向けにすべての値を公開する必要はない|
|World並列化|[Job経由の更新API](../../../Engine/Source/Runtime/Public/Runtime/World.h#L417)と[ゲームの実行経路](../../../Engine/Source/GameRuntime/Private/GameSession.cpp#L219)の違い。[MicroArrayはビルド時の選択](../../../Engine/Source/Runtime/CMakeLists.txt#L15)|並列APIの存在だけでゲーム全体が並列とは判断しない。依存関係と結果の再現性を試験してから有効化|
|取り込み|[Scene取込の既定値](../../../Engine/Source/ModelImport/Public/ModelImport/SceneImporter.h#L53)は入力512 MiB、展開1 GiB、1区画100万頂点・300万索引、最大1,024区画|[単独OBJの64 MiB](../../../Engine/Source/ModelImport/Private/ObjImporter.cpp#L45)と区別。設定を変えても個々の出力形式の制限は必要|

## 通常の環境設定から変更させないもの

- [AssetPack](../../../Engine/Source/Assets/Private/AssetPack.cpp#L37)のエントリ65,536、依存131,072、Shader 1件16 MiB・合計64 MiBは入力検証と資源保護にも使う。拡大時はCook・読込・互換テストを同時に更新する。
- [DataTable](../../../Engine/Source/Assets/Private/DataTable.cpp#L21)の65,536行、識別子128、名前1,024の制約と、Packのテーブル上限64 MiBは、インポート前に単位付きで表示する。
- [Play通信](../../../Engine/Source/ScriptPlay/Private/PlayTransport.cpp#L35)の版・ヘッダ長・形式識別子、GPUの構造体サイズ・配置・Dispatch制約は契約として固定する。互換性または入力検証の限度を無条件で撤廃しない。
- 容量上限が同じ数値でも、ジョブの詰まり、データ形式、GPUの制約、見た目の品質では意味が異なる。単一の上限変数に統合するのは避ける。
