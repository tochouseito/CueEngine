# M26 最終確認　CPU メモリと配布 SDK

## #279　CPU メモリの移行前後

[用途別の集計範囲と所有権](M26-05-Cpu-Memory.md) に加え、移行前・移行後・後続機能を含む最新版を比較した。メモリ基盤以外の変更も含むため、速度差のすべてを Allocator に帰属させることはできない。

### 同じシーンでの TracyX 計測

Windows x64、Visual Studio 2026、Development、TracyX と Memory Activity 有効。カメラ 1 台、Transform と MeshRenderer を持つ Cube 1,024 個、4 ワーカー。毎回 Transform の X を 1 ずつ進め、16,666,667 ns 刻みで World 更新と描画スナップショット抽出を実行した。件数、カメラ、先頭と末尾の行列も検査した。GPU 描画、Present、フレーム制限待ちは含まない。

- 各版で 120 回のウォームアップ後に 600 回計測し、先頭になる版を入れ替えて各 3 試行。時間と確保計測を別プロセスで実行した。計 18 キャプチャで各 600 件の `Migration.CpuFrame` を確認。時間は計数処理のない版の 1,800 件を集計し、p95 は昇順の 1,710 番目。
- 確保回数とピークは試験プロセス内の対象シーン生成から破棄まで。検証用コピーの計測版だけで C++ の new/delete と MemoryAllocator の PMR 下流を同じカウンターで計測した。通常の new だけを数えた予備測定は破棄し、PMR と Allocator から確保した既知サイズの増減を毎回検査した。直接の malloc、外部 DLL、ドライバーや GPU メモリ、計測用ヘッダーを含むプロセス常駐量とは集計範囲が異なる。
- TracyX メッセージ `M26Comparison` の確保数、解放数、ピーク、プール解放前、再利用ページ、解放後を各試行の標準出力と照合した。各版の確保数と解放数は一致し、バイト数は 3 試行とも同じだった。

| 版 | 総確保回数 | 600 回分の確保回数 | ピーク B | 破棄後 → trim 後 B | 中央値 ms | p95 ms |
|---|---:|---:|---:|---:|---:|---:|
| 移行前 b7bd03c | 776,060 | 645,600 | 3,210,954 | 0 → 0 | 0.540738 | 0.709021 |
| 移行後 c82a395 | 771,744 | 642,000 | 3,215,370 | 4,400 → 0 | 0.528791 | 0.678153 |
| 現行 6ef3118 | 771,744 | 642,000 | 4,302,506 | 4,400 → 0 | 0.546698 | 0.749525 |

移行後の 4,400 B のうち用途別統計の保持ページは 4,096 B。計数範囲の差 304 B も trim で解消した。用途別の使用中と予約中は 0 B。現行の 1 フレーム当たりの確保は 1,076 → 1,070 回。最新の p95 は移行前より約 0.041 ms 長く、速度向上は確認できなかった。

追加計測では移行前と現行の初期化直後の差が 1,016,072 B。MeshRendererComponent は 376 → 624 B、連続配置の ComponentPool は最初に 4,096 件を予約する。248 × 4,096 = 1,015,808 B で、ピーク増加分の約 93% に相当する。RenderObjectData も 368 → 408 B になった。既存の容量と参照寿命は今回変更していない。小規模シーンで予約量を抑える設計は別途検討できる。

### 回収と予算超過

Windows x64 Debug の次の 12 試験をそれぞれ `--repeat until-fail:3 -j 1` で実行し、36/36 成功した。

- Cue.Memory.Allocator、Cue.Memory.PagePool、Cue.Memory.CpuBudget、Cue.Assets.ResourceManager、Cue.GameRuntime.SceneStreaming
- Cue.Jobs.System、Cue.Script.Runtime、Cue.Script.Multiscene、Cue.Editor.MemoryPlay、Cue.Editor.Application、Cue.Runtime.World、Cue.Profiler.Core

同じ Host で Play の開始・停止・再開を繰り返した。Host 破棄後の Render と Frame の各 4,096 B は再利用用で、trim 後は 0 B。Scene の読込、取消、アンロードと予算超過からの復旧も成功した。SceneStreaming の最終試行で Asset の拒否 1 回、ピーク 10,872 B、確保・解放ともに 37 回、残量 0 B。実行中の所有分と解放後を区別した。[以前の Play 計測](M26-Extensions.md) は計上範囲が異なるため表には合算していない。

## #288　SDK から製品アプリまで

### 条件

- Windows x64、Visual Studio 2026、Windows SDK 10.0.26100.0。SDK は Development、スクリプトは Development と Debug、製品アプリは Release。
- `6ef3118` と修正したサンプル手順を使ったローカル SDK。配布記述子は `0.1.0-preview.60`、Build ID は `6ef31185e6fa14409ce2f20b769135a998349b56-dirty`。同じ番号の公開版にはこの変更が含まれない。
- 配布用の New-EnginePackage.ps1 と検証用の一時鍵でパッケージを作成。CueEnginePackageProbe から CueHub.Core のインストール処理を実行し、署名、内容、利用中の削除防止、プロジェクト生成を確認した。検証用の登録先を使用した。旧パッケージの検証用 Editor が起動中の再導入は同じバージョンの利用ロックで拒否され、その Editor を閉じてから新しい空の場所へ導入できた。
- SDK 利用時は `VCPKG_ROOT`、`CUE_ENGINE_ROOT`、`CMAKE_PREFIX_PATH`、`CMAKE_TOOLCHAIN_FILE` を環境変数から外した。生成された両プロジェクトの CMake キャッシュは導入先 SDK を指した。プロジェクトファイル、生成した CMake 設定、Visual Studio のプロジェクトに開発用チェックアウトのパスは見つからなかった。製品の起動設定とパッケージ記述にドライブ絶対パスがないことも確認した。

### 修正点と再確認

[RotateCube の手順](../../Samples/RotateCube/README.md) から SDK に含まれない文書へのリンク 5 件と、開発側のビルドを前提にした起動手順を取り除いた。[入門](../../Website/docs/first-app.md) から [制作例](../../Website/docs/production.md) に案内し、AnimationController、NavigationLinks を追加した。

1. 修正前後ともに全 8 サンプルが SDK の CueProjectTool による validate に成功。修正版の同梱 README と手元の修正版はバイト一致。SDK の Samples と移行ツールの Markdown 内の相対リンク切れは 0 件。ライセンス文書と移行・復旧手順の同梱も確認した。サイトは `npm --prefix Website test` が 19/19、`npm --prefix Website run build` も成功した。
2. SDK から RotateCube フォルダを空白を含む別の作業先にコピーした。新規制作の検証では、Hub が生成した空のプロジェクトに、入門に掲載した Start と Update をそのまま抽出して初期の EmptyBehaviour に適用し、Cube 1 個とスクリプトの割り当てをテスト用 Scene に記録した。手動での新規スクリプト作成と Inspector 操作は自動試験用のデータ準備で代替した。
3. 配布版 CueEditor でそれぞれ開くと、サンプルはルート、新規プロジェクトは Assets の下に CMakeUserPresets.json が生成された。CMakeLists.txt を別のプロジェクトから移す操作は不要だった。
4. Editor が用意したプリセットで `Cue.GameProjectBuild` を実行。両方で Debug の DLL と PDB の生成を確認した。Development で同梱 Editor の Play → Running → Stop を各 2 回行い、停止時の Scene ID が一致し未保存フラグが立たないことを確認した。
5. `cue-app-Release` の `Cue.GameAppPackage` で Cook とパッケージ作成を行い、App フォルダのみ別の場所にコピーした。ゲームとは別の作業ディレクトリから開始し、18 フレームと 100 フレームで終了する 2 回の実行を比較した。すべて終了コード 0、カメラ有効。最初のメッシュのワールド行列と 1280×720 の RGB 出力の変化を確認した。

| アプリ | Mesh 数 | 回転行列の先頭要素（18 → 100） | RGB が変わった画素数 |
|---|---:|---:|---:|
| RotateCube | 2 | 0.544639 → −1.000000 | 61,636 |
| 新規プロジェクト | 1 | 0.891007 → −0.866025 | 47,426 |

CMake は配布構成で使われない BUILD_TESTING と CUE_BUILD_PERFORMANCE_TOOLS を警告した。ビルドと起動は成功した。サイトの静的生成後には更新確認用の設定ファイルにアクセスできない警告があった。

今回は同じ PC 上で配布物の利用先を分離した。別の利用者による別 PC での手動操作、公開用署名、ネットワーク経由の導入、Visual Studio でのブレークポイント再確認は今回の試験範囲外。全 8 例のうち、今回の製品実行の対象は RotateCube と別途作成した新規ゲーム。
