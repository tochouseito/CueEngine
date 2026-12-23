# FrameGraph の Queue 同期と性能計測

対象は M06 #89、#91、#92、#96、#97、#99、#100、M07 #102、#103、#106、M24 #203、#207、#209。

## State と Queue の受渡し

- `ShaderRead` は Graphics では Pixel / Non-Pixel の両方を表す。Compute の宣言時には `NonPixelShaderRead` に正規化する
- `PixelShaderRead` / `NonPixelShaderRead` で使用段階を明示できる。Compute に Pixel 専用 State を宣言すると失敗する
- 遷移前 State を次の Queue が扱えない場合、Producer で Common に戻してから Consumer で必要 State にする
- Graphics 専用の開始 State を持つ外部 Resource は、Graph の `initial_barriers()` を Graphics に先行提出し、他 Queue はその Fence を待つ
- 同じ Read-only State の Graphics / Compute Read 同士は依存を作らない。UAV は書込み可能 State なので Read 宣言でも Queue 間の依存を維持する。最初に State の変更が必要なら、開始 Graphics 区間または直前の Producer で遷移する
- Copy Queue が Producer で Shader State を作れない場合は、最初の Reader に遷移を置き、残る Reader がその提出完了を待つ
- Write は先行する全 Reader / Writer に依存する。最後の Reader が Copy へ渡すため State を変更するときも、その前に他 Queue の Reader 完了を待つ。Copy Queue との受渡しには Common を使い、無条件の並列 Read を行わない
- Queue を跨いで使用する Transient Resource は途中の Alias 再利用を行わない。並列 Reader が残る Resource の復帰は最終 Graphics 合流後に記録する

`DX12MainFrameGraph` が開始・終了の Graphics 区間と各 Queue の提出を管理する。低水準の Executor を直接使う場合は、開始 Barrier と最終 Barrier の区間も呼出側が提出し、Queue 間の Fence 依存を接続する

## Command と記録準備

同じ Queue の連続 Pass は一つの Command List にまとめる。区間内部の依存は記録順で満たし、区間外の依存だけ Queue Fence で待つ。依存に使う値は `submit()` が返す Completion の `queue_identity()` / `fence_value()` であり、追加 Signal は発行しない

Build 後に描画枠ごとの Pass Callback を構築する。枠の初回記録時に Binding、Device、形状、用途を検証し Native Barrier 表を準備する。後続の区間はその表と Callback の部分範囲だけを使う。枠の再利用時には以下の単位で差分を処理する。

### 再利用と無効化の条件

| 項目 | 所有者と照合内容 | 更新と破棄 |
| --- | --- | --- |
| 提出計画 | `FrameGraphPlan::submissions()` が Build 後の Pass 順、Queue 種別、区間外の依存先、合流元を保持する。 | Build ごとに作成し、Plan と同時に破棄する。区間は最大で Pass 数。各区間で他の Queue ごとに最も後の Producer だけを待つ。実 Queue と Fence は実行ごとに決める。 |
| Native Barrier | `DX12MainFrameGraph` の描画枠ごとに 1 つの `DX12FrameGraphPrepared` を保持する。Plan ID、Device、Native Resource と生成番号を照合する。 | 各枠に Plan の Barrier 件数分を保持する。変更のあった Resource のみ再変換する。準備に失敗すると記録と再利用の両方を無効にする。 |
| Imported Texture | `DX12FrameGraphFrames` が Plan と固定の View 仕様、枠別の Descriptor を所有する。各 Texture の実体と生成番号を照合する。 | Descriptor は枠と同じ寿命で固定する。全件の検証後に変更分だけ書き、完了した組だけを公開する。SwapChain の RTV は今回の Back Buffer から毎回借りる。 |
| Placed Resource | Device ごとのキャッシュが同じ Alias Slot に属する一時 Resource をまとめて保持する。形状、形式、用途、Clear 値、Slot 内の順序を照合する。 | 所有 Graph の最終 Fence が完了してから返却する。再利用時は論理 Handle、View、Activation Barrier を再作成する。共有 Heap の容量は重複計上しない。保持上限は既定 16 MiB、0 なら保持しない。Resize、予算超過、Device 破棄で未使用分を回収する。 |

描画枠の準備・記録・破棄は Graph の所有 Thread が直列に行い、前回の GPU 完了後にだけ枠を書き換える。Device 上の再利用待ちの Slot は Mutex で保護する。各枠の可変 Buffer の保持予算は別枠で、同じ `reuseBudgetBytes` から設定する。再 Build と Resize では旧 Plan の View と実行表を破棄する。外部実体の世代が不明な場合は 0 を渡し、毎回検証する。世代が同じでも重複、欠落、Handle の所属と Pass の有効状態は別途照合する。

`create_inferred_texture2d` と `create_inferred_buffer` は除外後に残った使用宣言から必要な Flag と最初の使用状態を確定する。物理的な初期状態は Default の COMMON、Upload の GENERIC_READ、Readback の COPY_DEST に従う。明示指定した一時 Texture の用途と宣言が矛盾すれば Build で失敗する。

描画先を固定し、区間内に追加の Clear、転送、Barrier、Dispatch がない Pass は `allows_native_render_pass()` で明示的に許可する。実 GPU 上で対応 API が使える場合に `BeginRenderPass` と `EndRenderPass` を記録する。Tier 0 では D3D12 のエミュレーションで処理する。WARP と対象外の Pass では個別の Clear・Discard・Bind を維持する。

## CPU 時間

`IFrameGraphRecorder::performance()` は Backend 型を含まない所有 Snapshot を返す。DX12 実装は専用 Mutex で公開値だけを保護し、Graph 記録全体や GPU 待機中には保持しない

- `record`: 一つの Graph の各記録区間を合計した CPU 経過時間。初回の Native 表準備と Pass Callback を含み、Command の取得・Close・Submit は含まない
- `frameWait`: 同じ描画枠の前回 GPU 完了待機と Timestamp 結果の回収を含む経過時間。Resource Pool の acquire_wait と Command Pool の満杯待機は別区間であり、個別集計には含めない（Render 全体の計測には含まれる）
- `present`: Host が SwapChain の Present 時間を補う。Graph 単体では未計測
- 集計は直近 120 Sample の平均・nearest-rank p95・最大・直近値

## GPU 時間

描画枠が Queue ごとに独立した Timestamp Query Heap と Readback Buffer を所有する。Pass 本体の前後に Timestamp を記録し、同じ Queue で二点だけ Resolve する。最後の合流 Fence 完了後にだけ Map し、Queue 固有の Timestamp 周波数で時間へ変換する

- Graphics / Compute を計測する。Copy は `CopyQueueTimestampQueriesSupported` に対応する Device だけ計測する
- 未対応 Queue と未記録 Pass は `isAvailable == false` で返す。ゼロ時間と未計測を区別する
- `gpuPasses` は直近に回収した完了済み描画枠の値。現在 GPU が実行中の値ではない。各 Pass の `statistics` は全描画枠合算の直近 120 完了 Sample の平均・p95・最大を返す
- `completedGpuFrames` は計測を回収した枠数。Present 回数や GPU FPS を意味しない
- Pass の前後 Barrier、Queue Wait、Present は Pass 本体の時間へ含めない
- Query Heap は使用する Queue 種類ごとに生成し、Readback は描画枠の使用 Queue ごとに `Pass 数 × 16 byte` を確保する

計測そのものにも Query / Resolve / Readback の費用がある。負荷を比較するときは両条件で同じ計測設定を使い、Adapter、構成、VSync、FPS 上限、描画枠数、Sample 数を記録する

## 検証

- Builder: Compute の State 正規化、Graphics / Compute Read 並列、両 Reader に対する Write 依存、RenderTarget → Compute の Common 受渡し
- Executor: Common 開始 Buffer と Graphics 専用 ShaderRead 開始 Texture をそれぞれ Compute の Non-Pixel State へ渡し、終了 State へ戻す経路を WARP / Debug Layer で記録・提出する
- MainFrameGraph: 96 個の連続 Compute Pass を 2 Frame 実行し、Compute Queue の Fence 増加が 2 であること、全 Callback 実行、CPU Sample と GPU Timestamp 回収を確認する

### M07 の CPU 準備処理

Windows x64、GeForce RTX 3060。各試験で同じ入力を 1,000 回処理した CPU 経過時間の合計（µs）。左は毎回準備した場合、右は同じ Plan で再利用した場合。描画の提出と Present を含まないため、VSync、FPS 上限、GPU 時間は比較対象外。並行するビルドや他の検証の影響もあり、1 回の計測からフレーム全体の速度向上は推定できない。

| 構成 | #102 Binding と Barrier | #103 提出区間と依存 | #106 Imported Texture の View |
| --- | ---: | ---: | ---: |
| Debug | 53340.60 → 23689.60 | 91087.50 → 96.30 | 11152.60 → 3070.50 |
| Development | 2030.30 → 641.80 | 22667.20 → 73.10 | 2337.00 → 486.00 |
| Release | 1184.40 → 289.70 | 561.80 → 16.60 | 1703.10 → 64.70 |

- `CueDX12FrameGraphExecutorTests --hardware` は同じ描画枠で 6 件の Binding を確認する。毎回再準備すると Hit 0、Miss 6,000、変換 12,000。準備済みの表では Hit 6,000、Miss 0、変換 0。
- `CueFrameGraphBuilderTests` は 128 Pass の区間・依存探索を再現し、Build 済みの 16 区間の参照と比較する。探索は 127,000 回から 0 回。どちらも合計 16,000 区間、15,000 待機。実際の Queue への提出は別途 MainFrameGraph で検証する。
- `CueDX12FrameGraphFramesTests --hardware` は同じ枠の同じ外部 Texture に対して 2 View を準備する。毎回再検証すると Hit 0、Miss 1,000、書込み 2,000。生成番号を使うと初回のみ書き、Hit 999、Miss 1、書込み 2。

### M24 の互換性検証

Windows x64 の Debug、Development、Release で FrameGraph、Pipeline、Resource、Ray Scene のテスト 10 本を実行した。実機と WARP の切り替えを含めて構成ごとに 15 件、全 45 件が成功した。

- `CueDX12MainFrameGraphTests` は WARP の個別命令と `--hardware` の GeForce RTX 3060 で、描画先の画素、連続 Resize、古い Handle の拒否、再構築失敗からの回復を確認した。実機の Render Pass Tier は 0。テスト用の対応 Pass で Render Pass API の使用を確認した。Tier 1 以上の実機と PIX Capture は未検証。
- `CueFrameGraphBuilderTests` と `CueDX12FrameGraphResourcesTests` で用途と状態の矛盾を検出し、後者では WARP と `--hardware` の実機で Placed Resource を別 Graph から再利用できること、仕様差、待機失敗、保持予算、キャッシュ破棄時の動作を確認した。
