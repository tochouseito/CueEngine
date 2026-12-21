# ハードウェア対応状況

CueEditor の「編集」→「環境設定」→「グラフィックス」→「ハードウェア対応状況」で、使用中の GPU、ドライバー、CPU と機能ごとの状態を確認できます。Play の音声はゲームを起動した後に表示します。

## 状態の読み方

| 項目 | 意味 |
| --- | --- |
| 対応 | 実行環境がその機能を備えているか。未確認は「-」 |
| 利用可 | 現在の描画経路、初期化結果、接続状態で使えるか |
| 要求 | 設定またはエンジンが使用を求めているか |
| 有効 | 現在の実行経路で採用したか |
| 理由 | 未確認、非対応、併用不可、構成による制限、初期化失敗、未接続、ソフトウェア代替 |

例えば、Mesh Shader を要求してから Deferred に切り替えると、要求は ON のまま有効が OFF になります。Forward に戻すと、条件がそろっていれば再び使われます。Modern の描画対象に Masked が含まれる場合は、そのフレームで Classic を使います。状態には直近に公開したフレームの制約を反映します。

## 代替動作

| 機能 | 利用できない場合 |
| --- | --- |
| GPU | 次の実 GPU を試します。Editor の既定経路では実 GPU が使えなければ WARP を試します。製品 App は既定で実 GPU を必要とします |
| Modern、Mesh Shader、Inline RayQuery | Classic、Vertex Shader、通常の照明へ戻します。描画の初期化時にドライバーが拒否した任意の処理だけを除外して再構築します |
| VRS、Enhanced Barriers | 通常のシェーディングレート、従来のバリアを使います。領域指定を画面全体へ広げません |
| Tearing、Waitable | 該当する表示機能を外します。プレビューと実際の表示設定の違いは [ディスプレイ設定](DisplaySettings.md) を参照してください |
| 音声 | 出力を初期化できない場合や出力を失った場合は無音で続行します。再接続後の復帰には Play または App を再起動してください |
| CPU、タイマー、ジョブ | CPU Set を利用できない場合はアフィニティ等で見積もります。高精度タイマーが使えない場合は通常の待機へ、追加ワーカーを起動できない場合は呼び出し側での実行に切り替えます |
| ファイル | 非同期の範囲読み込みが使えない場合は同じ範囲を同期読み込みします。読み込み元によって呼び出し側が待つことがあります。同期経路の使用はファイルシステムの存続中に記録します |
| マウス、キーボード | 起動時、機器変更通知、フォーカス復帰時に接続を確認します。物理機器が未検出でも仮想入力やリモート操作を遮断しません |

WARP では DXR の対応が報告されても、既知の三角形に対する交差を検出できない環境があるため、Inline RayQuery を使う描画を無効にします。対応する実 GPU では引き続き利用できます。

現在の Windows 描画には DirectX 12 と Shader Model 6.0 以上を利用できるデバイスが必要です。デバイス喪失、メモリ不足、不正なデータ、アクセス権のエラーを「任意機能がない」として処理しません。

## C++ Script

`Behaviour` の `start()` や `update()` から現在の状態を取得できます。機器が使えない場合も値が返ります。利用中かの判断には `isEnabled` を使います。

```cpp
void update() override
{
    const auto audio = hardware_status(cue::HardwareFeature::AudioOutput);
    if (!audio.isEnabled)
    {
        // 例として、音に頼らず画面上の通知を表示する
    }
}
```

識別子と理由は [Hardware.h](../Source/Foundation/Public/Foundation/Hardware.h) に定義しています。Script ABI 21 で取得 API を追加しました。Play の通信形式は 25 です。Editor と PlayHost は同じ版を使ってください。

## 状態の所有

WindowsHost が機器を照会し、Host ごとの [HardwareManager](../Source/Platform/Public/Platform/HardwareManager.h) が値を保持します。描画条件は [SceneHardware](../Source/Renderer/SceneRender/Public/SceneRender/SceneHardware.h) で解決し、描画へ渡すコピーに適用します。埋め込み Play は Editor から表示機器の状態を受け取り、音声やタイマーは子プロセスの実測状態を使います。独立した Play と製品 App は自身のデバイスを照会します。
