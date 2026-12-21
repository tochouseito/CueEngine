# GPU 診断

DX12 の MainFrameGraph に登録した Graphics または Compute Pass から、GPU 上の値と検証失敗を確認できる。診断を使う Shader のみに Root UAV を追加する。通常の描画では診断用 GPU Buffer は作成されない。

## Shader と Pass の設定

1. Shader に `#include "GpuDiagnostics.hlsli"` と、未使用の Register を使う `RWByteAddressBuffer g_diagnostics : register(u0);` を追加する。
2. 対応する Root Signature で、同じ Register に `RootParameterType::UnorderedAccess` を宣言する。
3. Pass の execute で Pipeline を設定した直後に、`DX12FrameGraphContext::bind_gpu_diagnostics(rootIndex)` を一回呼び、返された Result を確認してから Dispatch または Draw を記録する。
4. 対象の Shader から `cue_gpu_printf(g_diagnostics, 100, threadId, uint3(x, y, z))`、検証失敗の記録には `cue_gpu_assert(g_diagnostics, condition, 101, threadId, uint3(x, y, z))` を使う。ソース内の識別用数値 ID は Pass 内で一意にする。浮動小数点値は `asuint` で渡せる。検証失敗時に実行を打ち切る必要があれば、Shader 側で明示的に分岐する。

同時に使える診断用 UAV は描画枠ごとに最大 8 Pass、記録は 1 Pass ごとに先着 16 件。超過した件数は別の通知にまとめる。並列 Thread 間で記録順序の保証はない。CPU 側で文字列を整形するため、Shader 内で可変長の文字列や任意の書式を評価しない。

## 通知

通常の Frame 再利用時または停止時に、提出済みの Fence が完了してから Readback する。通知は既存の Host Logger の `GPU` と Profiler の `gpu_diagnostics()` に届く。履歴は最後の 128 件まで。未計測時の Frame ID は 0 とする。

TracyX が有効な開発ビルドで接続している場合は、Frame Details の GPU diagnostics を開く。画像の記録は既定で無効。起動前に `CUE_TRACY_IMAGE_FRAME=33` と設定すると、接続中に処理した論理 Frame 33 だけが対象になる。番号は Viewer と同じ 1 始まり。定期記録ではこの変数を削除し、`CUE_TRACY_IMAGE_INTERVAL` を 60 など 2 以上の整数に設定する。BackBuffer の UI も記録される。接続が終了した場合や 256 Frame を超えて遅れた画像は送信しない。

実装例は `Engine/Tests/Renderer/Shaders/GpuDiagnostics.hlsl` と `Engine/Tests/Renderer/DX12MainFrameGraphTests.cpp` の ComputePass を参照。
