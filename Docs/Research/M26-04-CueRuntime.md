# M26-04　CueRuntime と SDK

## 配置と依存

- 開発用の独立した CueRuntime は CueEngine と同じ親の別ディレクトリへ置ける。独立した Git 履歴は配布に不要。
- [同梱版](../../Engine/Source/CueRuntime/README.md) は SDK に含めるソースのスナップショット。開発用と同梱版を一つのバイナリへ重複してリンクしない。
- `Cue.Foundation` は `CueRuntime.Foundation` を参照する。Error・Result の include 名と、Memory の `Cue.Memory`、`<Memory/...>` を維持する。
- Engine のジョブ実行と診断を利用する境界は [Jobs のアダプター](../../Engine/Source/Jobs/Public/Jobs/RuntimeServices.h)。GPU の確保と Fence による回収は引き続き RHI が持つ。
- [CMake の選択規則](../../cmake/CueRuntime.cmake) は CueRuntime 0.1.0 を要求する。開発時は絶対パスを指定できる。配布版の `engine.cueengine` がある場合は上書きを拒否する。

## 再現手順

単体試験は CueRuntime の README を参照。別のビルド先を使って Engine 全体を開発版に接続するには、通常の構成コマンドに次を追加する。

```powershell
cmake --preset windows-vs2026 -B out/with-runtime "-DCUE_RUNTIME_SOURCE_DIR=$((Resolve-Path ../CueRuntime).Path)"
pwsh -NoProfile -File Tools/CueRuntimeMigration/Tests/VerifySdk.ps1 -RuntimeCheckout ../CueRuntime
```

VerifySdk はサンプルのコピーから、開発用と同梱版それぞれの DLL および Static LIB を構築する。
同梱版の確認はサンプルに必要なモジュールを隔離したフォルダで実施する。配布物への署名や配信の試験は含まない。
スナップショットを更新するときは、変換器、公開ヘッダー、実装、テストを同じ版で同期し、単体と両 SDK の試験をやり直す。

## 実行結果

Windows x64 の開発用チェックアウトと同梱版で、変換器を含む 27 ファイルの SHA-256 が一致した。
両構成で RotateCube の Development DLL と Static LIB を作成し、DLL をそれぞれ同じ World の試験に渡した。
1 本のスクリプトを固定 16,666,667 ns で 120 回準備してから 600 回測定し、TracyX で
`ScriptSystem.Update` と `Script.UpdateCallback` を各 600 回確認した。
生成した Scene の SHA-256 と、計測前後の回転 Quaternion の内積（どちらも -0.0000019）が一致した。
実行結果の比較が目的で、各構成の速度差はこの試験から判断しない。

同梱版の CMake は、方式未指定と `native-cpp` の両方に移行案内を返し、開発用チェックアウトによる
CueRuntime の差し替えも拒否した。スクリプト編集用の構成に製品 App 用の `Cue.CpuMemory` を
含めないことは `Cue.Project.GameSdkCMake` で確認した。
