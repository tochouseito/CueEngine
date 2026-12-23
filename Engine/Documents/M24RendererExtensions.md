# 描画と解析の拡張状況

[CueEngine M24](https://github.com/tochouseito/CueEngine/milestone/25) は描画と編集、[TracyX M6](https://github.com/tochouseito/TracyX/milestone/7) は計測と比較を担当する。ここには作業中のローカル実装が扱える範囲を記す。受け入れ条件と完了判定は各 Issue で管理する。

## 試し方

- CueEditor の環境設定でグラフィックスを開く。まず Classic／Forward、Mesh Shader 無効で同じカメラを使う。Scene View のデバッグ表示を切り替え、Game View の通常表示と比較する。
- 「描画方式とライティング」の「テクスチャフィルタリング」で、トライリニア（既定）、ポイント、異方性 2x／4x／8x／16x を選ぶ。Scene View と Game View のマテリアルに共通で適用する。斜めから見た床や壁の模様で差を確認できる。設定は Editor の起動中だけ有効で、製品 App の既定値はトライリニアのまま。マテリアルの異方性反射とは独立している。
- ポストプロセスは「プロジェクトに保存」して製品 App を再ビルドする。影のカスケード設定など、表示中の View のみに適用する項目はこの保存には含めない。
- GPU Picking は読み戻しを後続フレームで処理する。Wireframe、Mesh Shader、スキニングや半透明を含む構成では CPU 選択へ戻す。
- DXR は環境設定 → グラフィックス → レイトレーシング (DXR) から選択する。対応する GPU でも初期状態は全項目が無効。設定は Editor 起動中のみ有効。
- TracyX 有効ビルドで、特定フレームだけ画像を取得するときは環境変数 `CUE_TRACY_IMAGE_FRAME` にフレーム番号を指定する。周期指定の `CUE_TRACY_IMAGE_INTERVAL` より優先する。[GPU 診断の組み込み](GpuDiagnostics.md)も参照。

## DDGI とレイトレーシング

Classic の Vertex Shader を選び、Scene View を通常表示にする。Forward と Deferred は同じ静的な Opaque／Masked メッシュを対象にする。DXR Tier 1.1 と Shader Model 6.5 に対応しない場合は通常の描画を継続する。

1. 受け面と色の付いた発光面を向かい合わせ、発光面がカメラの後ろに来るよう配置する。間接拡散光 (DDGI) を有効にすると、発光面の色が受け面に現れる。強度 0 ではこの寄与がなくなる。
2. 「Scene View にプローブを表示」を有効にして範囲を確認する。格子は World 空間の 8×4×8 点。間隔が 2 なら最も外側の点の間は X・Z が 14、Y が 6 となる。中心を部屋の中央に合わせる。格子の外側は 1 区間で徐々に無効になる。
3. 探索方向は 1 点あたり毎フレーム 64 本。6 方向の照度と距離の一次・二次モーメントを記録し、壁の向こうの寄与を抑えながら近傍 8 点を補間する。未交差の方向には通常の環境光を重ねない。履歴の重みを増やすと、静止した場面でのちらつきを抑えられる。
4. Scene と Game が同じ格子を読む。カメラ移動時は画面の蓄積のみを破棄する。配置、光源、材質、格子などの入力変更と「蓄積をリセット」では空間履歴も初期化する。
5. 光源別の影は各光源の影の有効設定に従う。環境遮蔽は間接光にのみ作用する。反射は画面外の物体の色、粗さ、金属度、自己発光、光源、環境マップを参照する。
6. 参照パストレースは 1～8 回の交差を指定できる。深度と背景を通常描画と共有し、対象面を独自の照明結果に置き換える。露出とトーンマッピングを残し、TAA、SSR、Bloom、天候や粒子などは重ねない。

格子は単一で、拡散光の反射は 1 回。薄い壁や格子間隔より狭い障害物では光漏れの可能性がある。スキニング中の変形や半透明はレイの交差対象に含めない。光源別の影・環境遮蔽・DDGI の受け側は通常の Vertex Shader と Deferred が対象。製品 App の設定と DXR 1.0 専用の描画経路は含まない。

## 投影デカールと材質の編集

1. Assets で投影用のマテリアルを作り、ベースカラーと必要なテクスチャを割り当てる。投影の不透明度はベースカラーとテクスチャのアルファの積。Masked ではカットオフ未満を除外する。法線マップはリニアで取り込む。
2. Mesh のないオブジェクトを用意する。例えばキューブを追加して Mesh を削除する。Inspector の「コンポーネントを追加 → デカール」からマテリアルを選ぶ。
3. Transform の位置で箱の中心、回転で投影方向、スケールの XYZ で幅・高さ・奥行きを指定する。ローカルの −Z へ投影し、+Z を向いている面にだけ貼る。箱が受け面と交差するように置く。親の Transform にも追従する。
4. Scene View のベースカラーと法線表示で確認する。投影はメッシュの色と法線に合成され、メッシュの形、深度、影の輪郭は変えない。複数の投影が重なる場合は描画スナップショットの順で合成する。

マテリアルの編集画面では以下を指定できる。

| 項目 | 設定と挙動 |
| --- | --- |
| 異方性反射 | 強度 −1〜1、回転 −360〜360 度。リニアの方向マップは RG を −1〜1 の接線空間の向きとして扱う。回転はこの向きに加算する。強度 0 で等方反射に戻る |
| クリアコート | 膜の強度、粗さ、専用法線とその強さ。専用マップを省略すると下地の法線に追従する |
| Sheen | 布の縁の反射を強度、色、粗さで近似する。粗さを上げると反射する範囲が正面側まで広がる |

拡張値を使ったマテリアルは `.cuemat` v6、デカールを含む Scene は v23、Prefab は v16 で保存する。旧データはそのまま読み込める。Play 通信は v23 のため、Editor と PlayHost は同じビルドを使う。

デカールは追加の描画コマンドを出さず、各メッシュの画素で投影箱を順に判定する。投影数が多い場合の空間分割は未実装。Deferred では接線と膜法線の保存先を共有し、Sheen 用の RGBA16F を加えた 6 枚の GBuffer を使う。モーションベクトルは必要な場合だけ別に出力する。

## 空・体積霧・雨・海

「編集 → 環境設定 → グラフィックス → ポストプロセス」を開く。天候は Scene View と Game View で設定を共有し、視点と履歴は個別に保持する。編集時は天候用の時計、Play と製品 App ではゲームの再生時刻を使う。新しい天候設定を変更して「プロジェクトに保存」すると、製品 App の再ビルド時に `postProcess` v4 が渡る。v1〜v3 も引き続き読み込める。

| 目的 | 設定と確認方法 |
|---|---|
| 昼夜と照明 | 「空と大気」で「空の自動生成」を有効にし、太陽高度を正負に動かす。「太陽と月を光源に追加」で昼は太陽、夜は反対側の月がシーンを照らす。既存の平行光は維持し、天体は影のない 1 灯を別枠で使う。 |
| 雲と光芒 | 雲量、底面の高さと厚さを指定する。天体がカメラの前方に来るように方位を変えて光芒を上げる。雲の透過率と画面の深度で光芒が弱まる。 |
| 霧 | 高さ霧の密度を上げてから方式を選ぶ。高さ霧は距離と高度で減衰、レイマーチは各画素で積分、フロクセルは視錐台の 64×36×32 セルで光を積分し再投影する。後者 2 方式は平行光と視点に影響範囲が近い点光源・スポットライト計 32 灯までを加算する。 |
| 雨 | 「天候と海」で降雨量を上げ、濡れ具合と跳ね返りを調整する。雨粒は実時間の積算誤差を避けるため各粒の ID と再生時刻から GPU で位置を求める。レンズ上の水滴は独立した画面効果。 |
| 海 | 「海面」を有効にし、視点より低い水位を指定して下を向く。雲・雨と共通の風速と風向で波が変わる。風速 0 で静水になる。 |

- 空は単一散乱の近似と 64×64 の 6 面で計算し、雲の密度には形状と細部の 3D ノイズを使う。雲とレイマーチ霧は低・中・高で 8・16・32 ステップ。天候を不透明描画の後、ガラスとパーティクルの前に合成する。半透明物そのものには霧・濡れを合成しない。
- 霧はシーン共通。局所ボリュームの配置と体積光への影は未対応。雨は各視点の周囲約 96 m を 512×512 の雨方向深度で判定する。雨を遮るのは既存の影描画で扱う静的な Opaque・Masked メッシュ。跳ね返りは面上の波紋で、水の蓄積や粒子の物理衝突は計算しない。
- 海は 64 m 周期の 2 次元逆 FFT で 64×64 の波高を求める。水面との交点から深度・法線・反射・白波を描き、1 画素が複数の波高セルを覆う距離では滑らかに平面へ近づける。水中の描画や浮力は未対応。
- 実 GPU での検査には `CueDX12SceneRendererTests.exe --weather-hardware` を使う。Scene と Game の同一視点で全画素を比較し、昼夜・雲・散乱・波・雨と画面外の屋根を検査する。

## 画面空間の遮蔽・反射と時間補間・ブルーム

「編集 → 環境設定 → グラフィックス → ポストプロセス」を開く。表示中の Scene View と Game View に共通の設定を適用する。Scene View の診断表示は Game View に影響しない。

| 場所 | 設定 | 調整方法 |
| --- | --- | --- |
| 画質 | 環境遮蔽（SSAO） | 強度 0 で無効。遮蔽の半径（0.01〜10、既定 0.75）は Scene の長さ単位で指定。奥行きと法線を使い、8 方向で手前の遮蔽物を探す。壁際や接地部への効き方は Scene View の環境遮蔽表示で確認できる |
| 画質 | スクリーン空間反射（SSR） | 強度 0 で無効。探索距離（0.1〜250、既定 25）を伸ばすと遠い面まで探索する。深度が交差した区間を 6 回細分化し、法線・粗さ・金属度・画面端からの距離で合成量を調整する |
| 画質 | 時間的アンチエイリアス（TAA） | 履歴の重み（0〜0.98、既定 0.9）は上限。残像が目立つ場合は下げる。再投影先の 4 画素を個別に深度検査し、近傍 3×3 画素の輝度と色差の分布、動き、色の変化に応じて履歴を弱める |
| 露出とブルーム | ブルーム（Bloom） | 強度 0 で無効。閾値付近で滑らかに高輝度を抽出する。光の広がり（0〜1、既定 0.65）が大きいほど離れた画素まで光が届く。レンズの汚れ（0〜2、既定 0）は光が広がった場所だけに手続き生成した模様を重ねる |

「プロジェクトに保存」して製品 App を再ビルドすると設定を引き継ぐ。画面効果の追加項目を変更すると `postProcess` v3 以降で保存する。v1 と v2 も読み込める。

- Forward と Deferred は同じ形式の補助面を出力する。不透明面では、法線・粗さと、発光と直接光を除いた RGB 別の間接光の割合を使う。SSAO はこの割合にのみ適用する。半透明面は SSAO の対象外。
- SSR は画面に見えている情報だけを使う。反射先が画面外に出た場合や深度が合わない場合は、元の環境反射を含む色を残す。半透明は不透明の深度を変更せず、奥から順に合成した最後の 1 面の奥行き・法線・不透明度を反射に使う。交差した透明面の厳密な順序や多層反射は扱わない。
- ブルームは各 View の HDR 入力を縦横それぞれ 1/2、1/4、1/8 に縮小し、1/4、1/2 へ順に合成する。各段を FrameGraph の独立した描画先として扱い、無効時は描画を省く。実行中に再構築せず切り替えるため、ポストプロセス対応 Graph は各効果の無効時にも補助面と縮小画像の格納領域を用意する。

## 内部解像度とモーションベクトル

「編集 → 環境設定 → グラフィックス → ポストプロセス → 画質」で内部解像度の倍率を 0.5〜1.0 に設定する。既定は 1.0。例えば 1920×1080 の画面で 0.75 を選ぶと、3D 描画には 1440×810 を使い、出力と UI は 1920×1080 を保つ。倍率の変更で GPU リソースを再確保しないよう、描画先は最大寸法のまま有効な描画範囲を変える。VRAM を削減する設定ではない。

- 「動的解像度」を有効にすると、指定倍率を上限に、最低倍率と GPU 予算に合わせて Scene と Game の倍率を一緒に変える。計測できた Graphics Pass の合計が予算の 105% を 4 回連続で超えると 0.05 下げる。85% 未満が 12 回続くと 0.05 戻す。重複する完了通知や未計測の Pass は加算しない。
- 「時間的アンチエイリアス」が無効なら空間補間を使う。有効なら 8 位相のジッターと各 View 専用の前回の色・深度を使う。画面外、隠れていた面、新しい ID、カメラの急変、表示・寸法の変更などで履歴が使えないときは現在の画像から復元する。歪みと雨滴を使う間は時間補間とジッターを止める。
- Scene View の「モーションベクトル」は静止時や履歴なしの画素を灰色で示す。赤の増減が左右、緑の増減が上下の画面上の移動を表す。ジッターを含めない。通常表示とモーションベクトル以外の診断モードは等倍で描く。
- 速度は同一 ID の剛体メッシュとカメラの動きが対象。ID のない手動 Snapshot では、同じ位置にある同じメッシュのカメラ移動だけを追う。スキニングの変形、半透明、粒子の個別速度は扱わない。
- 「プロジェクトに保存」で製品 App にも設定を渡す。等倍固定の既定設定は従来の形式で保存し、拡張設定には postProcess の第 2 形式を使う。

## Scene View のデバッグ表示

Scene View 右上の「通常」から表示を選ぶ。描画方式は環境設定で切り替える。表示に必要な描画経路を無効にすると通常表示へ戻る。Game View は通常描画を続ける。

| 表示 | 読み方 |
| --- | --- |
| GBuffer 一覧 | Deferred のみ。上段はベースカラー・ワールド法線・発光、下段は拡張材質・接線・深度。拡張材質の RGB は異方性反射、クリアコート、コートの粗さ。半透明、スキニングなど GBuffer 外の描画を除き、一覧ではクリック選択とギズモ操作を止める。 |
| 反射モデル、接線、材質の個別表示 | 拡散反射は青、PBR はオレンジ。接線は XYZ を RGB に変換する。異方性反射は −1 ～ +1 を黒～白に写し、クリアコート、コートの粗さ、布の光沢は 0 ～ 1 を濃淡で表示する。 |
| Entity ID | オブジェクトの ID を色に変換する。ID がない Snapshot では配列の位置を使う。色が一致しても同一の ID とは限らない。 |
| Meshlet ID | Classic／Forward で Mesh Shader を有効にし、ワイヤーフレームを解除する。実際に処理した Meshlet の番号で色分けし、通常の頂点描画を灰色にする。 |
| 重複描画 | 描画候補のメッシュが各画素を覆う回数を深度テストなしで加算する。背面、マスクで破棄した画素、完全に透明な半透明材質は数えない。黒 0、青 1、水色 2、緑 3～4、黄 5～8、赤 9～15、白 16 以上。実際の Pixel Shader 実行回数や GPU 時間とは異なる。 |
| VRS 領域 | Mesh Pass に設定したレートの範囲を重ねる。緑 1×1、黄 2×1、紫 1×2、赤 2×2。領域指定時はタイル境界に合わせた範囲を使う。未適用時は全面が緑。 |

## CueEngine と CueEditor

| Issue | 機能 | 現在の対応範囲と残作業 |
| --- | --- | --- |
| [#200](https://github.com/tochouseito/CueEngine/issues/200) | RHIでTexture1D・Texture3DとHDR形式を扱う | 1D・3D・配列の生成と用途別View、形式検証。全18形式の往復転送をWARP・実GPUで検証 |
| [#201](https://github.com/tochouseito/CueEngine/issues/201) | RHIでMipと配列要素ごとに状態遷移を管理する | Mip・配列範囲の検証とバリア。全Passでの範囲宣言への移行は未完 |
| [#202](https://github.com/tochouseito/CueEngine/issues/202) | DX12のEnhanced Barriersと従来方式を切り替える | 対応判定と従来方式への復帰。全リソースの一括移行は対象外 |
| [#203](https://github.com/tochouseito/CueEngine/issues/203) | Render PassのLoad・Store・Discardを制御する | 宣言を対応 Pass の BeginRenderPass／EndRenderPass に変換。WARP は個別命令を使用 |
| [#204](https://github.com/tochouseito/CueEngine/issues/204) | VRSで画面領域ごとのシェーディング頻度を調整する | 固定レートと領域別の設定、描画後に通常レートへ復帰 |
| [#205](https://github.com/tochouseito/CueEngine/issues/205) | Shader変更と依存ファイルを検出してPSOを再生成する | Editorで本体・Includeを監視。次のRender境界で再生成し、失敗時は旧世代を維持 |
| [#206](https://github.com/tochouseito/CueEngine/issues/206) | FrameGraphで未使用Passを除外する | 出力・外部副作用を起点に、未使用の処理を除外 |
| [#207](https://github.com/tochouseito/CueEngine/issues/207) | FrameGraphでResource Flagと開始状態を推論する | 使用宣言から必要なフラグと開始状態を推論し、明示した用途との矛盾を Build 時に拒否 |
| [#208](https://github.com/tochouseito/CueEngine/issues/208) | FrameGraphの出力を外部リソースへExportする | 外部リソースへの出力と状態の検証 |
| [#209](https://github.com/tochouseito/CueEngine/issues/209) | Graphをまたいで同一仕様の一時リソースを再利用する | 可変 Buffer のほか、Fence 完了後の Placed Buffer／Texture を Device 内で同一仕様の Alias Slot ごとに再利用 |
| [#210](https://github.com/tochouseito/CueEngine/issues/210) | FrameGraphの非同期ComputeとQueue間同期を最適化する | 独立処理と依存先のQueue間同期を分離 |
| [#211](https://github.com/tochouseito/CueEngine/issues/211) | FrameGraphとGPU資源の計測情報をTracyXに渡す | 描画フレーム番号、依存、使用期間、転送と診断の送信 |
| [#212](https://github.com/tochouseito/CueEngine/issues/212) | GPUのInstance遮蔽を前回と今回のHi-Zで二段階判定する | 前回の候補を今回のHi-Zで再検査。遮蔽物移動時も比較 |
| [#213](https://github.com/tochouseito/CueEngine/issues/213) | Meshletの遮蔽を二段階で再判定する | AS内で再検査対象を圧縮し、元の順序で一度だけ投入 |
| [#214](https://github.com/tochouseito/CueEngine/issues/214) | Hi-Zの複数Mipを一括生成する | タイル内で複数段を縮約。奇数寸法を検証 |
| [#215](https://github.com/tochouseito/CueEngine/issues/215) | GPUカリング段階ごとの統計を記録する | View 別の Instance・Meshlet・三角形の入出力を GPU 完了後に TracyX へ送信 |
| [#216](https://github.com/tochouseito/CueEngine/issues/216) | メッシュの三角形順序を調整しOverdrawを削減する | LOD・Material区画ごとに頂点キャッシュ最適化後の不透明な三角形を再配置。半透明順を維持 |
| [#217](https://github.com/tochouseito/CueEngine/issues/217) | 接線生成とNormal Mapをマテリアルに追加する | UVと位置の微分から接線を復元。縮退時は元の法線を使用 |
| [#218](https://github.com/tochouseito/CueEngine/issues/218) | Emissiveと発光テクスチャを追加する | 発光色・強度・テクスチャを保存し描画 |
| [#219](https://github.com/tochouseito/CueEngine/issues/219) | マテリアルのAOマップを間接光へ適用する | AOマップを間接光に適用 |
| [#220](https://github.com/tochouseito/CueEngine/issues/220) | 異方性反射をマテリアルに追加する | 接線に沿った強度、回転角、リニアの RG 方向マップを指定 |
| [#221](https://github.com/tochouseito/CueEngine/issues/221) | Clear Coatをマテリアルに追加する | 上層の強度・粗さ・法線マップと法線の強さを設定 |
| [#222](https://github.com/tochouseito/CueEngine/issues/222) | Sheenをマテリアルに追加する | 視線角度に応じた反射の強度・色・粗さを設定 |
| [#223](https://github.com/tochouseito/CueEngine/issues/223) | Decalをシーンに投影する | Transform で投影範囲と向きを編集し、色・法線を合成 |
| [#224](https://github.com/tochouseito/CueEngine/issues/224) | 反射モデル別のGBufferと解決処理を拡張する | 追加の材質情報をDeferred用のGBufferに保存 |
| [#225](https://github.com/tochouseito/CueEngine/issues/225) | Tiled Deferredのライトリストを追加する | GBuffer後に深度の最小・最大をタイル単位で集計。背景を除き、半透明では全灯を参照 |
| [#226](https://github.com/tochouseito/CueEngine/issues/226) | クラスタ生成とライト交差判定をGPUへ移す | GPUでView別のライト一覧を生成 |
| [#227](https://github.com/tochouseito/CueEngine/issues/227) | 平行光源の影をCascaded Shadow Mapsにする | Forward／Deferred 共通。影を有効にした平行光源ごとに近距離3区間と全域1区間を生成 |
| [#228](https://github.com/tochouseito/CueEngine/issues/228) | Shadow Atlasとライト別解像度を拡張する | 4096×2560 の固定 Atlas を有効灯数に応じて種別ごとに再分割。平行光16灯、点光源16灯、スポット64灯まで。影の枠を超えた光源も直接照明は維持 |
| [#229](https://github.com/tochouseito/CueEngine/issues/229) | 影のフィルターと接触影を追加する | 平行光・スポットのタイル内 PCF と点光源の面をまたぐ PCF。平行光の接触影は個別に有効化し、距離と強度を調整可能 |
| [#230](https://github.com/tochouseito/CueEngine/issues/230) | SSAOを追加する | 深度・法線と実空間の半径で遮蔽を求め、色成分ごとの間接光へ適用 |
| [#231](https://github.com/tochouseito/CueEngine/issues/231) | 不透明・半透明のSSRを追加する | 交差区間の細分化、粗さによる反射の調整、最後に合成した半透明面の深度と不透明度 |
| [#232](https://github.com/tochouseito/CueEngine/issues/232) | モーションベクトルと再投影用の履歴を管理する | View ごとの色・深度と、ID で追跡する剛体とカメラの速度による再投影 |
| [#233](https://github.com/tochouseito/CueEngine/issues/233) | DXRのBLASとTLASを構築・更新する | 静的な Opaque／Masked の BLAS を共有し、配置だけの変更時は TLAS を差分更新 |
| [#234](https://github.com/tochouseito/CueEngine/issues/234) | DXRパイプラインとInline RayQueryを追加する | 最近接検索は同じ TLAS で Inline RayQuery と DispatchRays を切替可能。照明処理は Inline 対応機に限定 |
| [#235](https://github.com/tochouseito/CueEngine/issues/235) | レイトレーシングで影を描画する | 平行光、点光源、スポットライトの直接光を個別に遮蔽 |
| [#236](https://github.com/tochouseito/CueEngine/issues/236) | レイトレーシングで反射を描画する | 交差先の材質、光源、発光と環境を評価。受け面の粗さで反射方向を変更 |
| [#237](https://github.com/tochouseito/CueEngine/issues/237) | レイトレーシングでAOを生成する | 間接光のみを遮蔽。通常 4 方向、ノイズ低減時は 8 方向と距離による重み付け |
| [#238](https://github.com/tochouseito/CueEngine/issues/238) | 参照用Path Tracingと累積描画を追加する | 1～8 交差、局所光と平行光、GGX、環境マップ、View ごとの蓄積・リセット |
| [#239](https://github.com/tochouseito/CueEngine/issues/239) | レイトレーシングのノイズを低減する | 反射・参照画像の時間蓄積と深度・法線による空間フィルター |
| [#240](https://github.com/tochouseito/CueEngine/issues/240) | Light ProbeとIrradiance Volumeで間接光を補間する | World 固定の DDGI 格子、照度と距離分布の更新、時間蓄積、8 点補間と Scene View の可視化 |
| [#241](https://github.com/tochouseito/CueEngine/issues/241) | 大気散乱・太陽・月・星空と昼夜変化を追加する | 太陽高度・方位の手動設定と24時間の時刻指定。月・星・平行光を同じ太陽位置に連動 |
| [#242](https://github.com/tochouseito/CueEngine/issues/242) | 高さ霧とローカルなボリューム霧を追加する | 高さ霧・レイマーチ・フロクセルに、中心・半径・濃度を指定する球状の局所霧を加算 |
| [#243](https://github.com/tochouseito/CueEngine/issues/243) | ノイズを自動生成し立体的な雲を描画する | 立体的な密度場、風、天体散乱、履歴の再投影 |
| [#244](https://github.com/tochouseito/CueEngine/issues/244) | 光源の遮蔽に応じた光芒を描画する | 天体の遮蔽率を周辺深度から補間し、画面端で減衰。雲の透過率も反映 |
| [#245](https://github.com/tochouseito/CueEngine/issues/245) | FFT Oceanと水面LOD・泡を追加する | 逆 FFT による波高・法線・白波と画素の大きさに応じた遠景の簡略化 |
| [#246](https://github.com/tochouseito/CueEngine/issues/246) | 雨粒と屋内遮蔽・水しぶきを追加する | 雨方向の最初の衝突面でGPU粒子を短い放物線のしぶきに変更。屋内遮蔽と波紋 |
| [#247](https://github.com/tochouseito/CueEngine/issues/247) | 雨天の濡れ表現とレンズの水滴を追加する | 遮蔽されていない面の濡れとレンズの水滴を個別に設定 |
| [#248](https://github.com/tochouseito/CueEngine/issues/248) | HDRシーンカラーとトーンマッピングを追加する | 後処理用のFP16中間色、トーンマッピング、UIとの分離 |
| [#249](https://github.com/tochouseito/CueEngine/issues/249) | 手動露出・輝度ヒストグラム・自動露出を追加する | View別の64区間の輝度分布、手動EV補正と自動露出 |
| [#250](https://github.com/tochouseito/CueEngine/issues/250) | Bloomを追加する | 3 段の縮小と 2 段の復元、光の広がりとレンズの汚れ |
| [#251](https://github.com/tochouseito/CueEngine/issues/251) | Motion Blurを追加する | カメラと剛体の画面速度によるブラー |
| [#252](https://github.com/tochouseito/CueEngine/issues/252) | 被写界深度とボケを追加する | 焦点距離と絞りによる深度依存のぼかし |
| [#253](https://github.com/tochouseito/CueEngine/issues/253) | レンズフレアと色収差・歪みを追加する | フレア、色収差とレンズ歪みの個別設定 |
| [#254](https://github.com/tochouseito/CueEngine/issues/254) | フィルム粒子・CRT・ヴィネット調整を追加する | 粒子、走査線、ヴィネットの調整 |
| [#255](https://github.com/tochouseito/CueEngine/issues/255) | TAAとカメラジッターを追加する | カメラジッター、深度検査付き 4 点補間、輝度と色差の分散による履歴制限 |
| [#256](https://github.com/tochouseito/CueEngine/issues/256) | 空間アンチエイリアスとシャープニングを追加する | 輪郭の平滑化とシャープニングを個別に制御 |
| [#257](https://github.com/tochouseito/CueEngine/issues/257) | 内部描画解像度と動的解像度制御を追加する | 固定倍率と完了済み GPU 計測に基づく動的制御。出力寸法は維持 |
| [#258](https://github.com/tochouseito/CueEngine/issues/258) | 空間・時間アップスケーリングを追加する | 線形色の空間補間と TAA。無効な履歴は画素単位で棄却 |
| [#259](https://github.com/tochouseito/CueEngine/issues/259) | CueEditorのGPU Pickingとワールド座標・法線取得を追加する | ID・深度の非同期取得。スキニング・半透明などの対象外構成ではCPUへ復帰 |
| [#260](https://github.com/tochouseito/CueEngine/issues/260) | CueEditorの複数選択と子階層選択を追加する | 複数選択、子階層選択と一括削除。InspectorとGizmoは主選択を編集 |
| [#261](https://github.com/tochouseito/CueEngine/issues/261) | CueEditorのGizmoにスナップを追加する | 移動、回転、拡縮のスナップ |
| [#262](https://github.com/tochouseito/CueEngine/issues/262) | CueEditorのコンソールと簡易描画統計を追加する | コンソールと描画統計 |
| [#263](https://github.com/tochouseito/CueEngine/issues/263) | GPU PrintfとAssertをフレームに対応づける | 上限付きGPUメッセージの回収とTracyX連携 |
| [#264](https://github.com/tochouseito/CueEngine/issues/264) | Scene Viewに材質・深度・照明のデバッグ表示を追加する | 主 View の材質、深度、照明、カメラと剛体の動き、Mip、反射モデル、接線、拡張材質と GBuffer 一覧 |
| [#265](https://github.com/tochouseito/CueEngine/issues/265) | Scene Viewに描画負荷とIDの可視化を追加する | Material ID・クラスタ光源数・Entity ID・Meshlet ID・重複描画・VRS 領域。粒子や UI は重複回数の対象外 |

## TracyX

| Issue | 機能 | 現在の対応範囲 |
| --- | --- | --- |
| [#29](https://github.com/tochouseito/TracyX/issues/29) | CueEngineのフレーム別GPU Pass時間を階層表示する | 論理フレームごとにViewとPassの時間を表示 |
| [#30](https://github.com/tochouseito/TracyX/issues/30) | FrameGraphのPassと依存関係を表示する | 実行順序、リソースと依存関係を表示 |
| [#31](https://github.com/tochouseito/TracyX/issues/31) | GPU資源の使用期間とメモリ再利用を可視化する | 使用区間と配置の再利用を表示 |
| [#32](https://github.com/tochouseito/TracyX/issues/32) | BarrierとQueue間同期を解析する | 状態遷移とQueue間の待機記録を表示 |
| [#33](https://github.com/tochouseito/TracyX/issues/33) | CPUメモリ・VRAM・転送量の推移を表示する | 割り当てと回収、UploadとCopyを区別 |
| [#34](https://github.com/tochouseito/TracyX/issues/34) | 描画とカリングの統計をView別に表示する | View名は既存のPass名から分類 |
| [#35](https://github.com/tochouseito/TracyX/issues/35) | フレーム同士を比較する | 基準の固定と選択フレームとの差を表示 |
| [#36](https://github.com/tochouseito/TracyX/issues/36) | GPU Printf・Assertの履歴を表示する | GPUメッセージと件数超過による欠落を区別 |
| [#37](https://github.com/tochouseito/TracyX/issues/37) | 要求したフレームの描画画像を確認する | 指定時に送信したフレーム画像を参照。未取得の過去フレームの画像は生成しない |

## 複数の光源から影を落とす

1. Inspector で各ライトの「影を落とす」を有効にする。別のライトの設定は変更されない。保存・再読込と Undo／Redo の対象になる。
2. 「編集 → 環境設定 → グラフィックス → シャドウアトラス」で、平行光のカスケード、PCF、光源種別ごとの解像度を調整する。Forward と Deferred で同じ設定を使う。
3. 固定サイズのアトラスを分割するため、同じ種類のライトが増えると1灯あたりの影の解像度は下がる。光量が正で影が有効なライトを描画用 Snapshot の順に割り当てる。点光源は1灯あたり6面を描画する。

Debug の WARP は Pixel Shader にデバッグ情報を残して最適化する。実 GPU の Debug は従来通り最適化を無効にする。WARP の初回描画で時間がかかる場合は、CTest のタイムアウトと画素判定の失敗を区別する。

## 再検証

`pwsh -NoProfile -File scripts/codex_build.ps1` の後、`out/build/windows-vs2026/Engine/Tests/Debug/CueDX12SceneRendererTests.exe` をリポジトリ直下で次の引数ごとに実行する。表示先のアダプター名を確認する。

| 引数 | 確認箇所 |
| --- | --- |
| `--overdraw-hardware` | 頂点描画の統計と、対応 GPU での Meshlet 出力数。AS なし、視錐台判定、三角形判定、全件棄却、視点復帰を 2 View で検証 |
| `--debug-views-hardware` | Scene View の ID、GBuffer、材質、重複描画、VRS の画素と Game View の独立性。対応時は Modern と Mesh Shader も検証 |
| `--post-hardware` | 主・副 View の SSAO、SSR、ブルーム、露出、材質、内部倍率の変更、時間補間、カメラ移動・遮蔽解除・出力リサイズ時の履歴 |
| `--scene-renderer-hardware` | 影の有無と方向変更、光源成分、View別の描画 |
| `--point-shadow-hardware` | Forward／Deferred の両 View で平行光・点光源・スポットの複数灯、発光、CSM、点光源の面境界、無効化後の復元を確認 |
| `--gpu-cells-hardware` | 遮蔽物の移動とカメラ移動、Hi-Z有無の画素比較 |
| `--pick-hardware` | 重なったメッシュの手前のIDと背景 |
| `--vrs-hardware` | 領域レート切り替えとUIの維持 |
| `--ray-lighting-hardware` | 2 View の影、Masked、AO、反射、DDGI、Probe 表示と参照画像の蓄積・リセット |
| `--ray-post-hardware` | HDR と通常の画面効果がある構成で同じ項目を検証 |

ソフトウェア描画の `--post` と `--pick` は別途検証する。実GPUでの成功だけでは WARP の動作を保証できない。計測の比較には同じ解像度、カメラ、GPU、構成と採取区間を使用する。

### 2026-12-23　#215 GPU カリング統計

TracyX の MeshPass（Scene View）と Secondary.MeshPass（Game View）で、候補と提出 Instance、入力と出力 Meshlet、入力三角形と MS 出力プリミティブを確認する。`Output meshlets` は Hi-Z の再判定を終えた AS が `DispatchMesh` へ渡す数。後段の三角形判定で全ての面が消えても、その Meshlet は数える。AS なしでは実際に投入した Meshlet 数を使い、頂点描画のみでは 0 とする。

計測時だけ View ごとにカウンターを初期化して加算する。既存の GPU 枠の再利用時に読み戻し、元のフレーム番号で `CueFG1 S` の末尾に追記する。旧記録の 8・12・13 項目には出力数がないため非表示とし、計測済みの 0 と区別する。

GeForce RTX 3060、Debug、Classic／Forward、2 枠で、1 個 1 Meshlet・12 三角形の Cube を使用。14 フレーム × 2 View の全 28 件で、2 フレーム後の直接読取値と TracyX のライブ受信・保存後の再読込が一致した。下表は Scene View ／ Game View の順。

| フレーム | 条件 | Instance 入力→提出 | Meshlet 入力→出力 | 三角形 入力→出力 |
| --- | --- | --- | --- | --- |
| 1–2 | AS なし | 3→3 ／ 3→3 | 3→3 ／ 3→3 | 36→36 ／ 36→36 |
| 3–4 | AS 視錐台 | 3→3 ／ 3→3 | 3→2 ／ 3→1 | 36→24 ／ 36→12 |
| 5–6 | GPU 区画判定を追加 | 3→2 ／ 3→1 | 2→2 ／ 1→1 | 24→24 ／ 12→12 |
| 7–8 | 三角形判定も有効 | 3→2 ／ 3→1 | 2→2 ／ 1→1 | 24→8 ／ 12→2 |
| 9–10 | AS で全件棄却 | 3→3 ／ 3→3 | 3→0 ／ 3→0 | 36→0 ／ 36→0 |
| 11–12 | 視点復帰・CPU 間接引数 | 3→3 ／ 3→3 | 3→2 ／ 3→1 | 36→24 ／ 36→12 |
| 13–14 | GPU 間接引数・AS 3 グループ | 135→135 ／ 135→135 | 135→90 ／ 135→45 | 1620→1080 ／ 1620→540 |

フレーム 5 と 7 では `MS invocations` が 64 ／ 32 から 128 ／ 64 になっても、出力 Meshlet は 2 ／ 1 のまま。全件棄却時を除き、各 View の読み戻し画素はカリング無効時と一致した。

`--overdraw-hardware` の回帰試験と WARP の `--overdraw`、CTest の GpuOcclusionCells・FilterMesh・SceneHiZ・FrameGraphFrames が成功。TracyX は Release の Viewer ビルドと Core・LiveFrameBridge のテストが成功した。変更前の保存済みキャプチャ 16 件も Viewer と同じパーサーで開き、従来の全 13 項目が一致し、出力 Meshlet だけが未計測になった。

### 2026-12-23　#261 Scene View の Gizmo スナップ

拡縮の刻みはドラッグ開始時のローカル Scale に対する倍率。単軸の操作では倍率が変わった軸だけを丸め、中央ハンドルでは全軸に同じ倍率を適用する。刻み 0.4 で X 軸を 27 ピクセル動かした再現試験では、初期値 (1, 1, 1) に対して修正前は (2.4, 0.8, 0.8)、修正後は (2.4, 1, 1) になった。

- Windows x64 の Debug、Development、Release で `Cue.Editor.Ui`、`Cue.Editor.Application`、`Cue.Editor.Document`、`Cue.Editor.SceneViewDebug`、`Cue.EditorHost.Process` が合格。UI の回帰テストでは押下時の不変性、X と Y、回転させた負の Z、全軸の拡縮、Undo と Redo を確認した。別途、Debug で Ctrl による一時スナップも確認した。
- 実 GPU 専用の設定で非表示の Debug EditorHost を起動し、Scene View に ImGui 入力を送った。初期値 (2, 3, 4) から各操作を独立して試し、刻み 0.4 で X は (3.2, 3, 4)、Y は (2, 2.4, 4)、中央は (2.4, 3.6, 4.8) になった。刻み 0.3 の X 軸、0.35 m の移動、20 度の回転も含めた 6 操作で、Undo と Redo 後の位置・回転・拡縮が操作前後と一致した。

## DDGI と DXR の検証結果

GeForce RTX 3060、Debug、64×64 の Scene / Game 用ターゲットで、`--ray-lighting-hardware` と HDR・画面効果ありの `--ray-post-hardware` を実行した。以下は読み戻した 8 bit 画素。通常の Vertex Shader で Forward と Deferred に同じ結果を確認した。

- 同じアルファ値の画像に対してしきい値を変えると、赤い平行光だけが遮られ、画素は (173, 149, 89) から (89, 149, 89) になった。
- 点光源とスポットライトのどちらに影を設定するかを交換すると、(89, 137, 89) と (137, 89, 89) が切り替わった。
- カメラ後方に赤い発光板を置いた場合、DDGI の有効化で受け面中央の赤は 0 から 133 に変化した。強度 0 と発光板を遠ざけたときは元に戻った。プローブ表示時は 441 サンプルのうち 56 点で Scene と Game の色が異なった。
- 同じ配置で参照描画の交差回数を 1 から 8 に変えると、中央の赤は 0 から 255 に変化した。通常の Bloom・TAA・SSR・走査線などを有効にした状態でも蓄積をリセットした最初の画素が一致した。

## 画面効果の検証結果

Windows x64 Debug、GeForce RTX 3060 の `--post-hardware` で 2 つの View に同じカメラを与え、GPU から読み戻した画像の一致を検査した。以下はテスト用のシーンで測った 8 bit の画素値で、処理速度の測定結果ではない。

- **SSAO** は Classic の Forward と Deferred の両方で、段差のそばの RGB が無効時の (137, 137, 224) から強度 1・半径 1 で (137, 137, 199) になった。赤の自己発光と緑の平行光は変わらず、青の間接光だけが暗くなった。半径を 0.05 にすると元の色に戻った。
- **SSR** は両方式で、赤い壁を映す鏡の中心の赤成分が探索距離 0.1 で 0、距離 5 で 255 になった。粗さを 1 にすると反射が消えた。不透明度 0.5 の鏡は 187、その手前に不透明な黒い板を置くと 0 になった。
- **TAA** は内部倍率 62.5%、カメラの Z が 515、Cube の Z が 512 の静止状態で 8 フレームごとに同じジッター位相を比較した。履歴の蓄積で画像が変化し、履歴を捨てると初回の画像と全画素が一致した。
- **ブルーム** は強度 1 で広がりを 0 から 1 に変えると、発光体から離れた画素 (43, 32) の赤成分が 5 から 168 になった。レンズの汚れの有無で差が出て、閾値を 64 にした場合と強度を 0 にした場合は無効時と全画素が一致した。

製品向け Release Shader は 79 種（新規コンパイル 43、再利用 36）の Cook を確認した。設定形式 v1〜v3 の読み込みと製品 App のパッケージ化を含め、関連 CTest は重複を除く 36 件中 35 件が成功した。残る `Cue.Renderer.DX12.PostProcess` はソフトウェア描画の WARP で 240 秒を超え、単独で再実行しても 20 分で完了せず停止した。上記の画素値は実 GPU で確認した結果であり、WARP で同じ出力になるかは未確認。

### 2026-12-23　最適化を有効にした構成での再検証

Development と Release の初回描画では、HDR の背景色が補助描画先にも登録され、描画時のゼロクリアと一致しなかった。両 View とも Motion、PostSurface、IndirectShare はゼロのクリア色を持つ独立した記述子で作成する。回帰テストは HDR 2 枚と補助描画先 6 枚の登録色を、最初の描画前に検査する。修正前の Development では `Scene.Motion` でこの検査に失敗した。

Windows x64、RTX 3060、Classic / Forward、Mesh Shader 無効。Debug、Development、Release で `CueDX12SceneRendererTests.exe --post-hardware` と `--weather-hardware` を実行した。追加の画素検証には同じテストの描画経路を使い、64×64 の Scene と Game の出力を GPU から読み戻した。以下の画素値は 8 bit。

| Issue | 確認結果 |
| --- | --- |
| #243 雲 | カメラを横に移動し、雲量 0 と 0.85、風速 0 と 12 m/s を比較した。7 フレームで手前の地形の延べ 13,455 画素は不変で、風速変更で空の 9,937〜9,946 画素が変化した。 |
| #248 HDR | 輝度 4 と 12 のトーンマッピング後の赤成分は 231 と 246。後者を −2 EV にすると 225。HUD の 256 画素は変化しなかった。 |
| #249 露出 | 明暗の異なる 2 視点の赤成分は手動で 33 と 231、自動で両方 120。カメラ交換後も両方 120、−2 EV で両方 61。 |
| #251 Motion Blur | 上下左右の移動で各 110 画素が変わり、移動軸に沿って残像が出た。静止時と停止後は無効時と全画素が一致した。 |
| #253 レンズ効果 | 光源を動かすとフレアの位置が変わり、遮蔽時は無効時と一致した。歪みと色収差を単独で切り替え、設定を戻すと元の画像に戻った。 |
| #254 フィルム粒子・CRT・ヴィネット | 粒子のばらつき、走査線の輝度、ヴィネットの範囲と強度の変化を確認した。HUD は変化しなかった。 |
| #256 空間 AA・シャープニング | 境界の隣接 2 画素の赤成分は無効時 (5, 188)、平滑化 (57, 181)、鮮鋭化 (0, 200)、併用 (0, 193)。変化は輪郭付近に限られた。 |

WARP の `Cue.Renderer.DX12.PostProcess` は Debug 116.60 秒、Development 33.55 秒、Release 20.41 秒でいずれも制限の 240 秒以内に完了した。`FilterViews` と `Vignette` も 3 構成で合格した。これらはテスト実行時間で、GPU の描画時間や実 GPU と WARP の画素一致を示すものではない。

### 2026-12-23　#252 被写界深度とボケの再検証

強くぼかすと 16 点のサンプルの間に小さな発光面が入り、中心が暗く抜けていた。小半径では円内の画素を中心まで集計し、大半径では各 View の線形 HDR と重みを縦横 1/4 に縮小してから円内を合成する。縮小時は 8×8 画素を距離で重み付けし、隣接する区画にも光を配分する。半径 4〜7 画素で元解像度と縮小像の結果を補間する。合焦面が背景へにじまないよう、参照元の深度からもぼかし半径を求める。

Windows x64、RTX 3060、Classic / Forward、Mesh Shader 無効。Debug、Development、Release の各構成で、暗い背景の手前に 4×4 画素の白い発光面を置き、64×64 の Scene と Game を読み戻した。明部はトーンマッピング後の赤成分が 128 を超える画素とし、上下左右につながる領域を数えた。

| 条件 | 修正前 | 修正後 |
| --- | --- | --- |
| 合焦距離 2.95 m、絞り設定 12 | 明部 52 画素 | 16 画素。被写界深度を無効にした画像と全画素一致 |
| 合焦距離 10 m、絞り設定 12 | 8 領域、中心の赤成分 32 / 255 | 1 領域、中心の赤成分 224 / 255 |

絞り設定を 1〜24 で変えると明部は 36 画素から 2,136 画素まで単調に広がった。発光面を横に移動した 9 位置でも明部は各 1 領域で、同じカメラの Scene と Game は一致した。区画境界で発光面の重心が X = 33 から 34 に移ると、背景の赤成分を差し引いたボケの重心は 33.06 から 33.95 に移った。被写界深度を使わない比較画像も各構成 74 枚が修正前と一致した。

回帰テストは `CueDX12SceneRendererTests.exe --post-hardware`（実 GPU）と `--post`（WARP）で実行できる。内部解像度 61×43 の右端に幅 1 画素の発光面がある場合も、端の区画の実際の中心に合わせて集計する。製品向け Release の Shader Cook では `ps_bokeh_prefilter` を含む 151 種を確認した。

## デカールとマテリアルの検証結果

Windows x64 Debug、GeForce RTX 3060 で以下を確認した。

- `--post-hardware` で投影箱を移動し、範囲外・裏面・厚さゼロでは投影が消えることを確認した。異方性の 90 度回転と同じ向きの RG マップを比較し、膜だけに法線を与えたときは下地の法線が変わらないことも確認した。赤の Sheen で粗さを 1 から 0 に変えると、テスト画面中央の R/G が 35/17 から 26/26 に変わった。
- `Cue.Editor.DecalPlay` は実際の PlayHost から親の変換を含む投影箱と材質 ID を受け取る。描画結果は上記の画素テストで別に確認する。
- `Cue.Editor.EmbeddedPlay` の既定の WARP では正常再生の検証中に 300 秒でタイムアウトした。同じ実行ファイルの引数末尾に `--hardware` を追加すると、実 GPU で通常再生・再開と障害時の分離を確認できた。ソフトウェア描画への自動切替はこの検証で失敗として扱う。

## 内部解像度と履歴の検証結果

Windows x64 Debug、GeForce RTX 3060 でテスト用の 2 つの View を GPU から読み戻した。WARP の後処理と選択を含む関連 CTest 20 件と、製品 App のパッケージ検証 1 件が成功した。後者は新旧の設定と F5・配布用の一致を確認するテストで、約 250 秒を要した。

- `--debug-views-hardware` で Classic／Forward、Classic／Deferred、Modern／Deferred、Classic／Forward の Mesh Shader 経路を確認した。内部倍率 0.5、画角 60 度、奥行き 2.5 の Cube の移動量 ±0.1 に対し、速度を示す赤成分は正方向 198、負方向 57、静止時 128 の許容差内だった。描画順の変更、新規 ID、履歴リセット、TAA 有効時の GPU Picking も確認した。
- `--post-hardware` で内部倍率 1.0、0.5、0.75 と出力 64×64 から 81×57 への変更を確認した。遮蔽物を外したフレームは、同じジッター位相で履歴を明示破棄したフレームと全画素が一致した。履歴を蓄積したフレームとは差が出た。
- 倍率の自動調整はテスト用の GPU 計測値を入力し、変更の判定回数、上下限、重複通知、欠測、Copy Queue の除外を確認した。実ゲームの GPU 負荷に対する効果は未計測。

## 接触影と Ray Query の実機検証

- Windows x64 / Debug / GeForce RTX 3060 で `CueDX12SceneRendererTests --point-shadow-hardware` を実行。Forward と Deferred の両方で、平行光の接触影を PCF の設定と独立して切り替えた。2 つの View それぞれで有効時は 4,096 画素のうち 30 画素の平行光成分だけが暗くなり、点光源・スポットの成分は変化しなかった。強度を 0 に戻したときは無効時の画素と一致した。
- 接触影は平行光の既存の Shadow Map から光源に沿った短距離の遮蔽物を検出する。画面空間での追加のレイ探索は行わない。Shadow Map の範囲外や 1 テクセル未満の遮蔽物は検出できない。
- Windows x64 の Debug、Development、Release で `CueDX12RaySceneTests` を実行。GeForce RTX 3060 での最近接の Instance ID は Inline と DispatchRays の双方で順に 7、12、未命中、23、未命中となった。`--warp` で非対応時に無効になることを確認した。DXR 1.0 限定の経路選択は模擬機能値で検証した。1.0 限定の実機は未検証。

## 三角形の並べ替えと天候の実機検証

Windows x64 の Debug で `CueDX12SceneRendererTests` を実行し、GeForce RTX 3060 の出力を確認した。

- #216　`--triangle-order-hardware` で頂点キャッシュ向けの並べ替えだけの場合と、さらに Overdraw 向けの並べ替えを行った場合を比較した。どちらも入力インデックス 48、三角形 16、VS 呼び出し 32、PS 呼び出し 7,376 だった。この規模のモデルでは PS 呼び出しの削減は確認できていない。
- #244　`--weather-hardware` で光芒を加える前後の画素の各バイトの差を合計した。全遮蔽で 0、部分遮蔽で 908,606、遮蔽なしで 1,429,416、画面端で 652,920、画面外で 0 になった。遮蔽と画面端での減衰を検査するための値で、物理的な光量への換算は行っていない。
- #242　同じ試験で局所霧を視野内に置くと画素が変化し、視野外に移すと元の画像と全画素が一致した。

## 先行実装の確認範囲

- Windows x64 の Debug で関連する CTest 37 件が成功した。WARP では影のない通常の Forward 描画に専用の Pixel Shader を使う。後処理、GPU Picking、VRS を確認した。影を使うときは既存の影あり経路に戻す。WARP で影ありの初回描画が長くなる可能性は残る。
- GeForce RTX 3060 の実描画から画素を読み戻した。Scene View と Game View の 97×79 の比較では、カメラと遮蔽物を動かした直後も Instance と Meshlet の二段階判定は無効時と全画素が一致した。影の方向を変更した後は遮蔽が解除され、他の光源の寄与が維持された。
- 製品用 Shader は速度出力あり・なしを含む計 75 種の Release Cook を確認した。Editor での手動編集、製品 App のパッケージ全体の起動、実プロジェクトの長時間負荷は未確認。
- TracyX の Core と LiveFrameBridge の 2 テストと Viewer の Release ビルドを確認した。フレーム 33 の指定で画像 1 枚を取得し、ライブと保存後の再読込で同じ診断と統計を確認した。Viewer の実画面上でのマウス操作は未確認。
