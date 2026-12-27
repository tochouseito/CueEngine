# M26 追加実装の再現手順

## #295　Play 終了

通常終了、送出中、子プロセス異常終了、応答停止を区別する。終了要求はその場で送出を試み、終了通知とプロセスの回収を別々に記録する。Editor 側のポーリングを 2.2 秒止めるケースも試験する。初回の Debug ビルド後、MemoryPlay、Multiscene、PlayLogs、ViewTimeout の4件を実行して成功。

全体回帰には [InvokeEngineRegression.ps1](../../scripts/InvokeEngineRegression.ps1) を使う。テスト一覧、JUnit、失敗・未実行を構成ごとに照合する。実行中のソースの変更で生成対象が変わる統合試験は再実行する。

初回の全体回帰はテスト追加前の 217 件中 213 件成功。RotateCube の製品 App は、統合試験の中で独立した Release ビルドを行っている間の構造体変更により異常終了した。CDB で再現し、Scene.obj と WindowsGame.obj の間で SceneObjectDescriptor のメンバー位置に 16 バイトの差異を確認。新しい作業フォルダで統一した入力から再作成すると成功した。回帰スクリプトは実行前後のソースのサイズ・更新時刻を比較し、変更があれば changed-inputs.txt に記録して非ゼロで終了する。過去のビルド結果が一致することまでは保証しないため、変更後は再ビルドする。

再試験はソースを固定し、同じツリーを使うテストは逐次実行した。Cue.Project.GameAppCMake は 352.05 秒、Cue.RotateCube.CueRuntime は 430.75 秒、Cue.RotateCube.CueRuntimeAuthoring は 445.74 秒で成功した。Cue.Script.GameConfigurations の 3 構成の互換性も確認した。4 件の再試験は合計 1,304.01 秒。

最後に既定の Debug を再ビルドし、今回加えた 4 件と変更の影響を受ける 35 件を逐次実行した。39 件すべて成功し、所要時間は 343.44 秒。実行区間の入力差分はなかった。Development の関連試験は 16 件すべて成功した。新規試験は Cue.Navigation.SceneBake、Cue.Assets.MaterialGraph、Cue.Assets.MaterialGraph.Dxc、Cue.Assets.MaterialGraph.Cook。最終版で全 221 件を一括再実行した結果とは区別する。

## #296　シーンの要求とメモリ

SceneStreaming のチケット・依存要求、材質およびエフェクトの差し替えを Asset、更新中の通知を Frame に分類。共有されるアセット本体、外部ライブラリやドライバーのヒープ、GPU リソースの寿命はこれらのコンテナと独立に扱う。

Windows x64、Development、TracyX 有効、M26SceneCheck、同一モジュール。変更前後それぞれ3回。Play のみキャプチャし、各回とも後続の Debug Play も終了まで検査した。Frame.Update の完了時刻とメモリ情報が全6回で揃ったフレーム 129〜401 を比較した。各条件の標本は819フレーム。CPU の時間はゾーンの長さ。メモリ列は各試行の最大値。

|実装|Asset 確保／解放|ピーク B|キャッシュ B|最終観測の使用中 B|プロセス常駐ピーク MiB|Update 中央値 µs|p95 µs|
|---|---|---:|---:|---:|---:|---:|---:|
|変更前|2／2|1,112|0|0|140.97|89.016|183.101|
|変更後|14／7|9,336|0|6,080|141.74|93.854|149.849|

実行中の未解放には、状態照会できる要求の所有分を含む。計上範囲が異なり、バックグラウンドでビルドと WARP 試験も実行中のため速度差を断定しない。別の CueSceneStreamingTests でメモリ上限による拒否1回、復旧後の再要求、取り消し・破棄を確認した。ピーク9,240 B、確保16回、解放16回、セッション破棄と trim 後は使用中・予約中とも0 B。CueGameVisualTests も成功。

[MeasureSceneStreaming.ps1](../../scripts/MeasureSceneStreaming.ps1) で試験バイナリ、検証プロジェクト、TracyX の capture と csvexport、空の出力先を指定する。変更前後の2フォルダを [CompareSceneStreaming.py](../../scripts/CompareSceneStreaming.py) へ順番に渡す。接続した対象とフレーム範囲を混同しないよう PID に対応するループバックのポートのみを使用する。

## #297　障害と配布

検証用に prepare_dependencies.ps1 の InstallRoot と WorkingRoot を通常のビルドから隔離する。Visual Studio 2026 同梱の vcpkg で ThirdParty/vcpkg.json の復元に成功した。ソースのダウンロードとバイナリのキャッシュは既存のものを利用。CMake の VCPKG_INSTALLED_DIR に今回の InstallRoot を指定し、配布ファイルも同じツリーから選ぶ。別の Windows マシンでの試験とは区別する。

Windows 上でローカル試験用の一時鍵を使ってパッケージを生成し、CueHub.Core から隔離した保存先へインストールした。初回は新規 RotateCube の製品 App が 120 フレームを描画して正常終了。カメラ未設定の空のプロジェクトなので、この試験で確認したのは配布・ビルド・起動まで。

[verify_vs_debug_play.ps1](../../scripts/verify_vs_debug_play.ps1) で Visual Studio 2026 Community の実インスタンスに接続。Debug Play の自動アタッチで RotateCube.cs の 15 行から 16 行へのステップ、25 行の例外とローカル値 3、別プロセスでの再アタッチと正常停止を確認した。試験の .cs は生成 C++ への行対応を使っている。

GPU は ID3D12Device5 の RemoveDevice でテスト用 WARP デバイスの喪失を発生させる。完了照会、待機、終了、別 Host の再初期化までを検査する。描画用リソース生成中に試験が強制切断すると d3d10warp.dll でアクセス違反を観測した。試験側で投入済みの Update・Render と Graphics Fence の完了を待ってから喪失を注入し、次の step に同じ HRESULT が返る条件を維持した。修正後の Development は 3 回連続で通過。実機の電源断やドライバーリセットは発生させていない。

最終版の配布テストでは、開発 PC の global.json 指定の .NET SDK 10.0.403 がないため、隔離したフォルダから SDK 11.0.101 で net10.0-windows をビルドした。NuGet 復元は行っていない。配布 SDK を再生成し、Hub で新しい保存先に導入した。新しい 2 種類を含む全 8 サンプルのプロジェクトとスクリプトリスト、共有 Controller、マーカーのモデルと材質、Annex の同梱を確認した。

導入先 SDK の Samples/AnimationController を別の書き込み可能な場所へコピーし、同じ SDK で作った新規プロジェクトの CMakeLists.txt を配置した。CUE_ENGINE_ROOT には導入先を指定し、CUE_GAME_BUILD_APP=ON、Windows x64、Release で Cue.GameAppPackage を生成。App の 14、61、105 フレーム目の PPM は、#301 の開発版で Controller 名を変更して保存した後の同一描画フレームの PPM と 3 枚とも SHA-256 が一致した。

## #298　Material Editor

1. [AnimationController](../../Samples/AnimationController/README.md) の Marker.cuemat を Material Editor で開く。Tint を Saturate に接続し、Base RGB として使用する。
2. ノードに数値、ベクトル、テクスチャ、UV、時間、ワールド位置・法線、演算、チャンネル抽出、Fresnel などを選ぶ。出力は Base RGB、Metallic、Roughness、Emission RGB。未接続部分は既存のマテリアル設定を使用する。
3. 関数に仮引数と処理を置き、同じ式を複数のノードから呼ぶ。インスタンスのパラメーターを変更し、解除した場合は定義側の初期値に戻ることを確認する。

グラフを持つ .cuemat は形式 7。旧版はグラフなしで利用できる。関数は材質ごとに最大 8 個、各引数は最大 3 個、再帰不可。別材質から取り込んだ定義はコピーで、その後の変更を自動配信しない。インライン展開後の GPU 命令は最大 16。循環、未接続入力、無効な参照、容量超過を拒否する。Cook では HLSL を生成して DXC で検証し、実際の描画には統合テーブルに格納した命令と共通 Shader を使う。パラメーターの違いで PSO を追加しない。マスク判定は従来の Alpha 設定を使う。

## #299　Animation Controller

[従来の速度 1 軸](M26-11-AnimationEditor.md) と [Controller サンプル](../../Samples/AnimationController/README.md) を併存させる。Controller には定義 ID と名前、パラメーター、状態、遷移を保存する。クリップ番号は割り当てるモデルに対応させる。Float・Int・Bool・Trigger による条件、優先順位、遷移時間、割り込み、Exit Time に対応する。Exit Time は状態に入ってから待つ最短の正規化時間。2D ブレンドは Float 2 個を使う。クリップのイベント、ボーンマスク、上書き・加算レイヤー、Root Motion、足の IK は Mesh 側で個別に設定する。

CueEditor の Scene 保存時に、編集した定義を Content/Animation 配下の ID 名の .cueanimcontroller に保存する。共有編集と独立コピーを区別し、別プロセスが変更した定義を上書きしない。同じ定義を参照する 2 体でも時計や入力は別々である。Scene にも確定時の定義を含め、別 Scene、Play、製品 App はその保存時の設定で再生する。同一クリップを用いる複数状態の区別には Play の状態番号を使用する。Controller と Scene は別々のファイルで、複数ファイルをまたぐ一括の原子保存は行わない。

## #300　Navigation

[Navigation の設定と検証手順](M26-13-Navigation.md) と [NavigationLinks](../../Samples/NavigationLinks/README.md) を参照。Scene 形式 26 と Prefab 形式 19 に対応する。Editor で指定した床やリンクをプレビューし、Bake 後に Scene を保存する。保存した形状・エージェント条件と一致する場合にタイルを復元する。差分更新は Worker 側で行い、入力世代が古くなった結果を採用しない。障害物の連続移動で再構築が追いつかない間は Agent の移動を保留する。

保存対象は Scene 内の先頭の有効な Agent の設定 1 組で、Agent がなければ先頭の有効な Surface と既定値を使う。保存上限は 4 MiB。異なる体格や追加 Scene を連結した初回の経路網は実行時に生成する。障害物はワールド外接箱を使うため、細長い斜めの障害物では実際より通路が狭くなる場合がある。

## #301　制作と実行の統合試験

Windows x64、Visual Studio 2026、Windows SDK 10.0.26100.0、Development、Python 3。既存の出力を上書きしないよう、通常のプロジェクトを共有しない検証用の CMake ツリーと毎回新しい出力先を指定する。このスクリプトは検証用ツリーの CUE_GAME_PROJECT を切り替える。先にリポジトリの手順で依存を用意し、BUILD_TESTING を有効にしておく。

```powershell
cmake --preset windows-vs2026 -B D:/CueEngineTests/M26Build -DBUILD_TESTING=ON
pwsh -NoProfile -File scripts/VerifyM26Authoring.ps1 -BuildDirectory D:/CueEngineTests/M26Build -OutputDirectory D:/CueEngineTests/Run01
```

[VerifyM26Authoring.ps1](../../scripts/VerifyM26Authoring.ps1) はソースとコンテンツだけを複製し、EditorApplication の Undo・Redo・保存・再読込と子プロセスによる Play・Debug Play、Cook 済み App を順に検証する。UI のマウス操作や人手による画面確認を代行する試験ではない。Debug Play は試験用デバッガーの接続を確認し、Visual Studio との接続は #297 で別に検証する。

|試験|確認結果|
|---|---|
|Controller の編集|共有名を変更し、Undo・Redo・ファイルの再読込を実施。2 体とも同じ定義を参照し、実行状態は分離|
|Play・Debug Play|待機、歩行との合成、走行、方向転換、Trigger、待機復帰、もう 1 体の独立を両方で確認|
|製品 App の姿勢|1280×720 の 14・61・105 描画フレームで上段の重心 X は 427.42、715.02、838.66 px。下段は 12,430 画素の位置と色が 3 枚とも一致|
|材質の差分 Cook|Tint だけを変更し、同じ App の 14 フレーム目に 2 体とも赤優勢から緑優勢に変化|
|入力とゲーム UI|形式 21 の GameUI は保存し直さず Play と Debug Play で実行。横長、4対3、縦長の領域で装備ボタンとスライダー、表示文とゲージの連動、表示領域外の入力除外を検査。製品 App は 60 フレーム目の中央パネルで背景以外の画素が上下それぞれ 79,716。製品 App ではクリック入力も文字の内容も画像からは判定していない|
|経路の編集|Bridge の Bake をファイルに保存し、再読込時の再構築タイル数は 0|
|経路の実行|Play・Debug Play で要求、遮断、開扉、到着の順序を検査。製品 App の 20 フレーム目は X = −9、320 フレーム目は子メッシュ中心が (8.94, 2.45, 0.014) で上段に到着|

[CheckControllerFrames.py](../../scripts/CheckControllerFrames.py) は上段と下段を別々に検査する。初回は上段の一部が下半分にかかり、比較が誤判定した。マーカー間隔を 1.2 m から 1.8 m に広げ、カメラを中間位置に置いて再試験した。画面と Tick の対応は負荷や環境によって変わるため、調査時は出力した各フレームの completedSimulationTicks も照合する。
