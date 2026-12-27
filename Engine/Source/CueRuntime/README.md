# CueRuntime 0.1.0

CueRuntime は CueEngine とゲームモジュールが共有する C++20 の基盤です。
このディレクトリだけでビルドできます。Foundation の Error と Result、メモリ確保・ページ・MicroArray、
世代付きの参照と回収、リフレクションの定義を持ちます。

## 単体テスト

```powershell
cmake -S . -B out/standalone -G "Visual Studio 18 2026" -A x64
cmake --build out/standalone --config Debug
ctest --test-dir out/standalone -C Debug --output-on-failure --no-tests=error
pwsh -NoProfile -File Compiler/Tests/Verify.ps1
```

CMake の利用側は `CueRuntime.Foundation` と `Cue.Memory` をリンクします。
診断と同期実行のコールバックは `HostServices` に渡します。所有者はコールバックの完了まで生存させます。
単体試験では同一スレッド上、Engine ではホストの実行サービス上で処理します。

[変換器の仕様](Compiler/README.md) に対応する C# はビルド時に C++ へ変換します。
構文・型検査はこのディレクトリで実行でき、出力した Behaviour のコンパイルにはゲーム用の Script SDK が必要です。
Runtime の C++ ライブラリ、公開ヘッダー、単体試験に CueEngine をリンクする必要はありません。
