# M33-05 製品 App の Engine ライブラリ再利用

[Issue #358](https://github.com/tochouseito/CueEngine/issues/358) のローカル検証記録。配布方法と切り替え方は[梱包手順](../../Tools/Packaging/README.md)を参照。

## 比較条件

- 同一 PC、Windows x64、Visual Studio 18 2026、MSVC 19.52.37032.0、v145、Windows SDK 10.0.26100.0、Release。ベースは `09abb7a`、バージョンは両方とも `0.1.0-preview.63`。
- 変更前と変更後の作業ツリーから、同じ配布用ビルドディレクトリで `New-EnginePackage.ps1 -PrepareOnly -AllowDirtyLocal` を実行した。ローカルの署名前 ZIP と Manifest を比較し、公開やインストール先の変更は行っていない。
- 各 SDK 内の `Samples/RotateCube` を D ドライブの別々の空ディレクトリにコピー。サンプルの全ファイルの SHA-256 が一致することを確認した。ゲームのルートに各 SDK の `Templates/GameWorkspace` の CMake ファイルを配置した。
- Editor の製品ビルドと同じ構成で CMake の生成から `cmake --build <tree> --config Release --target Cue.GameAppPackage --parallel` の終了までを測定。生成構成は従来の Debug・Development・Release から Release 単独に変更。両方とも初回は空のビルド先を使い、続けてファイル変更なしで再度生成とビルドを行った。
- ゲームのスクリプト変換、コンパイル、リンク、Shader とアセットの Cook、App の配置を含む。SDK 作成、ダウンロード、Editor 起動、ゲーム起動は含まない。各条件 1 回の経過時間であり、他の PC や公開ジョブ全体の所要時間を示すものではない。

## 計測結果

| 項目 | 変更前 | 変更後 | 差 |
| --- | ---: | ---: | ---: |
| 初回ビルド | 175.99 秒 | 53.45 秒 | 122.54 秒短縮（69.6%） |
| うち CMake 構成生成 | 7.23 秒 | 8.50 秒 | 1.27 秒増加 |
| 変更なしの再ビルド | 20.38 秒 | 17.41 秒 | 2.97 秒短縮（14.6%） |
| うち CMake 構成生成 | 5.56 秒 | 5.17 秒 | 0.40 秒短縮 |
| 製品ビルド先の EngineSdk 配下に生成した .obj | 136 個 | 0 個 | 136 個削減 |
| SDK ZIP | 262.62 MiB | 286.84 MiB | 24.22 MiB 増加（9.2%） |
| SDK 展開後 | 749.80 MiB | 915.56 MiB | 165.76 MiB 増加（22.1%） |
| 製品 App フォルダ | 20,667,335 B | 20,667,335 B | 変化なし |

変更前後とも初回に Shader を 155 本コンパイルし、再ビルド時は 155 本すべてを再利用した。製品 App は両方とも 21 ファイルで、起動と Cook 済みデータによる回転を確認した。変更前も差分ビルドではローカルのオブジェクトを再利用できるため、初回に比べると短縮幅は小さい。

SDK には製品用の静的ライブラリ 32 本と照合情報を追加した。追加分のファイル内容は ZIP 圧縮後 20.15 MiB、展開後 151.62 MiB。ZIP 全体の増分には再リンクに伴う `CueEditorHost.pdb` の変化なども含まれる。配布用 SDK を作る側に Release のコンパイルが 1 回加わる。ユーザーが作成する製品 App には SDK の .lib は入らない。

## 回帰確認

- 既存の形式 1 と、CueProjectTool で新規作成した形式 2 の RotateCube で、Editor の編集・再読込、Play、Debug Play、製品ビルド、App の回転を確認した。
- Preview 61 のサンプルを同 SDK で構成生成後、同じ生成先に今回の SDK を指定した。バージョンヘッダーとリンク先が更新され、プロジェクト記述のハッシュを維持したまま起動できた。旧版の生成先は検証用コピーに限定した。
- `CUE_GAME_PREBUILT=OFF` で 136 個の Engine オブジェクトを再生成し、製品の起動試験を実施。Debug、Development、ソースのみの SDK、MicroArray 設定不一致ではソースを選択し、互換性のない `REQUIRED` では構成生成を拒否した。
- `Cue.Project.GameLibraries` は SDK バージョン、buildId、ABI、ツールチェーン、CRT、設定差、ファイルの欠損と破損を確認する。配布用の統合試験では今回の SDK を展開して、製品のビルド先に Engine の .obj が生成されないことも検査する。
