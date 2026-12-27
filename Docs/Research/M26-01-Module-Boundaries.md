# M26-01 モジュール境界と基礎機能の移管準備

[Issue #275](https://github.com/tochouseito/CueEngine/issues/275) の比較基準は `b7bd03c`。対象は [ADR-0001](../Decisions/0001-architecture-boundaries.md) の境界と [ADR-0002](../Decisions/0002-build-system-source-of-truth.md) の CMake 定義。開発者作業用の [#114](https://github.com/tochouseito/CueEngine/issues/114) は確認時点で対象の指定がなく、今回の完了判定に含めない。

## 1. 依存関係の照合

`Engine/Source` 内の 52 ターゲット（STATIC 39、INTERFACE 8、実行ファイル 5）を調べた。公開ヘッダーの所有元をパスから引き、`#include` に明記した参照を `target_link_libraries` と比較した。参照元と参照先の組ごとに一度数え、公開ヘッダーに現れる場合は PUBLIC または INTERFACE を要求する。

| 検査項目 | 変更前 | 変更後 |
|---|---:|---:|
| 走査対象の C++ 実装・ヘッダー | 478 | 490 |
| 上記ターゲット間の明示した直接依存 | 200 | 279 |
| 他のターゲットの推移依存に頼った直接 include | 78 | 0 |
| 公開ヘッダーで使用しているのに PRIVATE の依存 | 2 | 0 |
| 明示したリンク依存の循環 | 0 | 0 |
| Foundation の直接利用元 | 18 | 43 |
| Memory の直接利用元 | 5 | 8 |

直接依存の増分は従来暗黙だった 78 組に、EditorHost の Audio と WindowsHost の Memory を加え、ECS の未使用の Foundation 直接指定を除いた結果。公開ヘッダーの参照に合わせ、GameRuntime と WindowsHost の Assets を PUBLIC に変更した。

同じ公開ディレクトリを共有する `Foundation/Diagnostics.h`、`Profiler/CpuZone.h`、`GameRuntime/EffectAudio.h` は、それぞれ `Cue.Diagnostics`、`Cue.Profiler.Zones`、`Cue.EffectAudio` の所有とした。生成する EngineVersion、外部の TracyX と PIX、プロジェクトごとに生成する App、テスト、サンプルは表のリンク集計から除いた。PlayHost が使う `create_scene_renderer` の実体は DX12 にあるため、SceneRender ヘッダーだけを読んでいても DX12 のリンクが必要となる。マクロで生成する include、動的読み込み、コールバック経由の依存は静的集計の対象外。

### 変更したリンクの一覧

行は利用する側、列は変更先。`Cue.` 接頭辞を省略した。公開列は INTERFACE も含む。

| 利用側 | 公開へ追加・変更 | PRIVATE へ追加 | 公開から PRIVATE へ | 直接指定を削除 |
|---|---|---|---|---|
| Animation | Foundation | — | — | — |
| Assets | Foundation | — | — | — |
| ECS | — | — | — | Foundation |
| Editor | — | Assets、Foundation | — | — |
| Editor.Ui | Assets、Foundation、Math、RenderData、ScriptData | Scene | — | — |
| EditorHost | Foundation、Math、Platform、Renderer.FrameGraph、Runtime、Runtime.Frame、Scene | Audio、Renderer.RHI | SceneRuntime | — |
| EditorIde.Windows | — | Foundation | — | — |
| EffectAudio | Foundation | — | — | — |
| GameHost.Windows | Script | Assets、Foundation、Memory、Platform、RenderData、Renderer.FrameGraph、Renderer.RHI、Scene、ScriptRuntime | GameRuntime | — |
| GameRuntime | Assets、Foundation、Math、Runtime、Scene、Script | — | SceneRuntime | — |
| Jobs | Foundation | — | — | — |
| Logging | — | — | Platform | — |
| ModelImport | RenderData | — | — | — |
| Physics | Foundation | Math | — | — |
| Platform.Windows | Foundation | Memory | — | — |
| Profiler | — | — | Memory | — |
| ProjectBuild | Foundation | — | Project | — |
| ProjectBuild.Windows | Foundation | Assets、Platform、Project、Scene | — | — |
| Renderer.DX12 | Assets、Platform | Math、RenderData | Renderer.SceneRender | — |
| Renderer.Passes | Foundation | — | — | — |
| Renderer.SceneRender | Math、Renderer.RHI | — | — | — |
| Runtime | Foundation | — | — | — |
| Runtime.Frame | Foundation | — | — | — |
| Scene | Foundation | — | — | — |
| SceneRuntime | Assets、Foundation、Math | — | — | — |
| Script | Foundation | — | — | — |
| ScriptPlay | Foundation、Math | Assets | Scene | — |
| ScriptRuntime | ECS、Foundation | — | Scene | — |
| ScriptRuntime.Windows | Foundation | — | — | — |
| WindowsHost | Assets、Foundation | Memory | Jobs | — |
| CueAssetCooker | — | Foundation、Platform | — | — |
| CueEditorHost | — | Platform | — | — |
| CuePlayHost | — | Assets、Platform、Runtime.Frame、Scene | — | — |
| CueProjectTool | — | Foundation、Platform | — | — |
| CueWindowsHost | — | Platform | — | — |

## 2. CueRuntime に移す境界

```mermaid
flowchart TD
    EditorHost --> GameTools[Editor と ProjectBuild]
    GameHost --> Session[GameRuntime]
    Session --> ScriptRuntime
    ScriptRuntime --> World[Runtime の World]
    World --> ECS
    World --> Assets
    Assets --> Memory
    ECS --> Memory
    Platform --> Memory
    Profiler --> Memory
    Logging --> Platform
    Memory --> Foundation
    subgraph 移管対象の基礎部分
      Memory
      Foundation[Foundation の Error と Result]
    end
```

図は主な利用方向だけを示す。`Cue.Runtime` は World・フレーム進行を担う既存のモジュールで、独立開発する CueRuntime とは別の責務を持つ。

| 契約 | 移管時に維持する責務 |
|---|---|
| `Foundation/Error.h`、`Foundation/Result.h` | エラー種別、操作名、成功値の所有と失敗の伝播。例外を ABI 越しに渡さない。 |
| `MemoryAllocator`、`MemoryBuffer` | CPU 予算、アラインメント、再確保と失敗時の元領域保持。Buffer は返却に必要な状態を所有し、PMR の利用者は Allocator を借用する。 |
| `PagePool`、`PageLease`、`MicroArray<T>` | ページの取得と返却、要素の構築と破棄。どの Component に適用するかは ECS が決める。 |
| `memory_activity()` | 成功した確保と返却の累積値を提供する。Profiler が差分を採取し、外部へ送る。 |

最初の移管は [#278](https://github.com/tochouseito/CueEngine/issues/278) で行う。既存の `cue` 名前空間、公開 include パス、Result の使い方を維持し、同一プロセスで同じ基礎実装を二重にリンクしない。GameInput、表示設定、Hardware、Asset ID、Project のバージョン検査、World・Scene、GPU メモリと Fence は引き続き CueEngine が管理する。文字列・Path・乱数・パーサー・型情報は利用条件と最小依存を確認してから移管を判断する。

### 直接利用元

- **Cue.Foundation** を公開契約で使うのは `Cue.Animation`、`Cue.Assets`、`Cue.Audio`、`Cue.Diagnostics`、`Cue.Editor.Ui`、`Cue.EditorHost`、`Cue.EditorIde`、`Cue.EffectAudio`、`Cue.EngineInstallation`、`Cue.Foundation.Windows`、`Cue.GameRuntime`、`Cue.Jobs`、`Cue.Logging`、`Cue.Math`、`Cue.Memory`、`Cue.ModelImport`、`Cue.Physics`、`Cue.Platform`、`Cue.Platform.Windows`、`Cue.Profiler`、`Cue.Project`、`Cue.ProjectBuild`、`Cue.ProjectBuild.Windows`、`Cue.ProjectTools`、`Cue.Renderer.DX12`、`Cue.Renderer.FrameGraph`、`Cue.Renderer.Passes`、`Cue.Renderer.RHI`、`Cue.Runtime`、`Cue.Runtime.Frame`、`Cue.Scene`、`Cue.SceneRuntime`、`Cue.Script`、`Cue.ScriptData`、`Cue.ScriptPlay`、`Cue.ScriptRuntime`、`Cue.ScriptRuntime.Windows`、`Cue.WindowsHost`。
- **Cue.Foundation** を実装内で使うのは `Cue.Editor`、`Cue.EditorIde.Windows`、`Cue.GameHost.Windows`、`CueAssetCooker`、`CueProjectTool`。
- **Cue.Memory** を公開契約で使うのは `Cue.Assets`、`Cue.ECS`、`Cue.Platform`。
- **Cue.Memory** を実装内で使うのは `Cue.GameHost.Windows`、`Cue.Platform.Windows`、`Cue.Profiler`、`Cue.Runtime`、`Cue.WindowsHost`。

## 3～10. 重複の解消と所有権

| 項目 | 変更後の責務 | 維持する条件 |
|---|---|---|
| 3. Platform | `IFile::write_exact` が短い書き込みの再試行と転送数の検証を担当。通常保存、Windows の置換保存、FileLogSink が利用する。 | Flush と Close、置換時の一時ファイル回収、ログの部分行再送防止は各所有者に残す。 |
| 4. Profiler・Logging | 構成側で計測の有無を決め、Memory だけが自身のコンパイル定義を設定。Logging は File API を実装内で参照する。 | Debug・Development では TracyX 有効時に自動集計する。単体計測は `CUE_ENABLE_MEMORY_ACTIVITY=ON`。Release は集計しない。 |
| 5. ECS・World | `WorldHierarchy.cpp` に親子、アクティブ状態、カメラと Transform 同期を集約。二つの `entities` は `collect_entities` で同じ生存判定を使う。 | World が Slot、世代と更新順を管理。Scene 指定時はその Scene の件数で予約する。 |
| 6. Assets | `RetainedResourceCache` が強参照・依存先の重複控除・予算超過時の退避を担当。Effect の親子は同じ ID と内容の検証を通す。 | 読込中の共有と弱参照は ResourceManager に残す。予算から外れた後も利用者の参照は有効。 |
| 7. Renderer・RHI | `DX12SceneMeshes` が Mesh 定義の検証、LOD、Skin、Meshlet 準備と登録世代を管理。同期・非同期の登録結果を `apply_prepared` で反映する。 | 新規 Handle は待機前に所有する。LOD 単独更新時は既存 Meshlet を維持。転送・公開、記録済み Lease と Fence の回収条件は変えない。 |
| 8. GameRuntime・Script | `ScriptComponent.cpp` が Scene の登録、`ScriptEffect.cpp` が再生操作を担当。Ray / Shape の結果変換、GameSession の Transform 検索を共通化した。 | ScriptSystem は ABI、実行順、World への入場検査を担当。既存の Native C++ と保存形式を維持する。 |
| 9. Editor・Host | `EditorEditingState.h` に非公開状態を置き、設定 UI と診断表示を分離。App 設定の更新競合チェックと、描画の直接参照を集める規則を共通化した。 | Editor は参照 ID を所有する。同期読込では元の Snapshot の寿命内だけ借用する。 |
| 10. コード品質 | 分割先と変更対象の制御文に波括弧を追加。置き換えた内部処理を削除し、必要なテスト自身に依存を明示した。 | 既存の公開 API、Script ABI、ファイル形式を維持する。未変更の全ファイルを一括整形する作業は含まない。 |

大きな実装の行数は `DX12SceneRenderer.cpp` が 14,739 → 13,988、`EditorHost.cpp` が 6,510 → 5,233、`ScriptSystem.cpp` が 2,833 → 2,684、`World.cpp` が 1,804 → 1,505、`ResourceManager.cpp` が 1,115 → 880。分割先にも実装があるため、行数はファイルごとの責務の変化を示す。

## 検証

### 構成と確認内容

| 対象 | 確認した内容 |
|---|---|
| 通常の Windows x64 Debug | `pwsh -NoProfile -File scripts/codex_build.ps1` が成功。既存の構成は TracyX 有効、Transform の MicroArray 無効。 |
| 独立した Debug 構成 | TracyX とメモリ集計を無効、`CUE_ENABLE_TRANSFORM_MICRO_ARRAY=ON` として EditorHost と関連テストをビルド。Memory、ResourceManager、World、WorldParallel、Profiler、Logging、FileSystem、GameSession の 8 件が成功。 |
| 単独のゲーム用 CMake | `Cue.Project.GameSdkCMake` が成功。Script 編集だけの構成に Memory・Profiler・DX12・Host を追加せず、App 構成で計測設定を読み込むことを確認。さらに単独 App 構成で TracyX を有効にし、Development の `Cue.Profiler` をビルド。生成された `Cue.Memory` のコンパイル定義には Debug・Development のみ集計が入ることを確認。 |
| Editor から製品 App | `Cue.RotateCube.NativeCpp` が成功。一時プロジェクトの Transform を編集、保存、再読込。Play と Debug Play で回転し、停止後に編集値が保たれた。Release App をビルドして別の作業ディレクトリから起動し、Cook 済みのデータと回転を確認。 |

### 回帰テストの観点

- `MemoryAllocator` の予算を超えた要求を集計せず、Allocator の破棄後も所有する Buffer を返却するときに解放量が反映されること。計測を無効にしたときは双方とも 0 になること。
- `IFile::write_exact` が部分書き込みを継続し、非空の要求に対して 0 バイトや要求を超える書き込み結果を拒否すること。書き込み失敗後に同じログ行を再送しないこと。
- `World::entities` の全体列挙と Scene 指定で、生存中の Entity だけを同じ並びで取得できること。古い世代の参照から再利用後の Entity が見えないこと。

### 実行結果と制約

Debug の登録 199 件と実行ログのテスト名を照合し、再試験を含めて全 199 件の成功を確認した。構成を変えて再実行した試験は重複して数えていない。

- `windows-vs2026-debug` の 190 件を 2 並列で実行し、初回は 189 件が成功。`Cue.EditorHost.ResizeMinimizeRestore` は最大化要求から 15 秒以内に状態が変わらず失敗した。ほかのビルドとテストの終了後、 `--repeat until-fail:3` により同じ試験を実施し、最大化・最小化・復帰・終了が 3 回連続で成功した。操作の待機時間は変更していない。並列実行時に再発する可能性は残る。
- `Cue.Project.GameCMake` と `Cue.Script.GameConfigurations` が成功。後者は Debug・Development・Release のゲーム DLL をビルドして同じ PlayHost で読み込み、プロパティと終了時の処理を確認した。
- `Cue.Project.GameAppCMake` はほかの試験と並行した初回に制限時間の 360 秒に達した。単独再試験では上限を変えず 308.67 秒で成功した。Scene、Shader とその Include の変更による再パッケージ化、失敗からの回復、日本語名とビルド設定の変更を含む。
- 残りの 4 件は同じ Debug 構成で 1 件ずつ実行し、合計 540.04 秒で全件成功した。失敗・スキップはいずれも 0 件。
- Editor の統合テストは EditorHost の実装と Windows のデバッガーを使う。Visual Studio の DTE 操作、全パネルの手動操作、全 GPU での描画比較は対象外。
- この段階では SceneRenderer が FrameGraph の記録と提出、EditorHost がプロジェクトの切り替えと編集手順、ScriptSystem が実行中のインスタンスと ABI を管理する。これらの寿命を変える分割は個別の検証を伴うため、今回の変更には含めていない。

### 追加検証した 4 件

| CTest | 所要時間 | 確認した内容 |
|---|---:|---|
| `Cue.WindowsHost.Display` | 1.05 秒 | ボーダーレスとウィンドウの切り替え、VSync とティアリングの設定、無効なモニター番号からの復帰を確認した。排他フルスクリーンは別の手動試験。 |
| `Cue.RotateCube.Legacy` | 264.09 秒 | 旧形式のサンプルを一時複製し、Transform の編集・保存・再読込、Play、Debug Play、Release App での回転を確認した。試験前後で `.cueproj` の内容が一致した。 |
| `Cue.RotateCube.NativeCppTables` | 261.94 秒 | 新規プロジェクトの CSV を再取り込みし、攻撃力 12 → 15、敵 HP 32 → 35 を Play と Release App で確認した。日英の表示切り替え、翻訳キーが見つからない場合の代替表示、Debug Play も通過した。 |
| `Cue.Packaging.TaggedRelease` | 12.91 秒 | GitHub CLI を模擬し、署名と配布手順を含むオフライン検証 98 項目が成功した。実際のタグ作成や Release 公開は行っていない。 |
