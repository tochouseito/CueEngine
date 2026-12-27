# M26-02　既存機能の統合調査と引き継ぎ

[#276](https://github.com/tochouseito/CueEngine/issues/276) の対象は、制作手順を通して既存機能の接続を確認し、不足と移行先を決めること。初回の対応表には修正前に再現した差が残っている。現在の動作は下表の修正記録と合わせて読む。

## 15分野の対応表と21項目の修正

各分野のリンク先に Engine、Editor、Script、保存・再読込、Play、製品 App、サンプルを比較した表と調査根拠がある。番号は表の各行の修正に対応する。

| 分野・初回の対応表 | 修正番号と内容 | 制作時・実行時の確認点 |
|---|---|---|
| [1 セーブ](M26-02-Save-Data-GameUI.md) | 18 スロットと Script の接続 | Play と Debug Play は共有。製品、検証専用起動は別の保存先 |
| [2 ゲームデータ](M26-02-Save-Data-GameUI.md) | 3 CSV の変更検出 | 未取り込みの値を混ぜず、再取り込み後の攻撃力と HP を照合 |
| [3 ゲーム UI](M26-02-Save-Data-GameUI.md) | 8 クリック消費、15 文字列と Bar | UI 内のクリックで攻撃を実行しない。文字列は UTF-8 のバイト数で扱う |
| [4 Scene・Prefab](M26-02-Scene-Components-Input.md) | 4 依存の列挙、21 本文上限 | 画像・Effect 参照と4,097個の Transform を確認。制作本文は8 MiBまで |
| [5 Component・Script](M26-02-Scene-Components-Input.md) | 9 画像変更、10 通知、18 セーブ | 実行中の変更は停止後の編集データに自動反映しない |
| [6 InputManager](M26-02-Scene-Components-Input.md) | 2 設定検証、7 パッド状態の送信、8 入力消費 | キー変化がないフレームもパッドの変化を伝える |
| [7 物理・衝突](M26-02-Physics-Animation-Audio.md) | 6 初回移動、14 形状の境界値 | 初回の移動前の姿勢から判定。親の拡縮を含めて検証 |
| [8 アニメーション](M26-02-Physics-Animation-Audio.md) | 5 イベント編集 | ID だけの変更も履歴と保存に残し、実行時の通知を照合 |
| [9 オーディオ](M26-02-Physics-Animation-Audio.md) | 14 ループ範囲、16・17 明示収録と依存確認 | ID だけで指定する音源を製品に収録。音源の取得と出音の評価は区別 |
| [10 エフェクト](M26-02-Effects-Materials-Assets.md) | 4 Prefab 参照、12 時間、13 入力名 | 遅延と子の寿命を含めて終端を決定。未知の入力名は拒否 |
| [11 マテリアル](M26-02-Effects-Materials-Assets.md) | 9 実行中の変更、19 新規作成と画像指定 | GPU 転送が完了してから適用。Editor で画像を解除・再設定して収録 |
| [12 アセット管理](M26-02-Effects-Materials-Assets.md) | 4 依存検証、16・17 収録設定と一覧 | Play は Content、製品は Pack を参照。明示収録しても起動時にすべて常駐させない |
| [13 カメラ・描画](M26-02-Camera-Profiling-Packaging.md) | 1 画面効果、20 投影設定 | Inspector の度数と保存時のラジアンを往復。主カメラは Script で明示選択 |
| [14 計測・デバッグ](M26-02-Camera-Profiling-Packaging.md) | 10 Script 通知、11 Play 応答監視 | 通知と実行失敗を区別。転送が進んでいる場合と応答停止を区別 |
| [15 Windows 製品ビルド](M26-02-Camera-Profiling-Packaging.md) | 1・2 設定と配布物、16・17 収録、21 本文上限 | 新規 Project での変換ツール用 DLL の配置も修正し、別ディレクトリで起動 |

## 再検証の記録

- [1〜5](M26-02-Fixes-01-05.md) は設定の破損、再取り込み、Prefab の参照、イベントの変更を検査した。
- [6〜10](M26-02-Fixes-06-10.md) は同一の入力列と実行時の値を比較した。入力は注入による試験で、実機の USB 接続は検証外。
- [11〜15](M26-02-Fixes-11-15.md) は表示応答、エフェクトの時間と入力名、物理・音声・UI の境界値を検査した。
- [16・17](M26-02-Fixes-16-17.md) は同じ製品 exe に対して明示収録の有無を比較した。無音の試験音源で出音の品質は未確認。
- [18〜21](M26-02-Fixes-18-21.md) は新規 RotateCube を編集・保存し、Play、Windows デバッガーを接続した Debug Play、製品の初回起動と再起動を確認した。4,097個はオブジェクト数で、描画する Cube は1個。画素の完全一致、Visual Studio の手動操作、配布 SDK の新規インストールは検証外。

## 後続作業

優先順位は、別の実体に操作が届く危険や結果が食い違う条件の確認を先にし、制作機能の拡張をその後に置く。以下は未実装または追加検証が必要な項目で、上記21項目の合格には含めない。

| 優先 | 担当 | 受け入れ条件 |
|---|---|---|
| 1 | [#289 Scene・Play](https://github.com/tochouseito/CueEngine/issues/289) | 同じ Scene の2つの実体を識別し、一方だけを操作する。破棄後の操作を拒否し、停止後に編集データを保つ |
| 1 | [#290 描画・環境設定](https://github.com/tochouseito/CueEngine/issues/290) | 起動 Scene 破棄後の空、環境光、IBL の採否を両 Host で検査。主カメラや描画設定が無効な理由を確認できる |
| 1 | [#291 物理](https://github.com/tochouseito/CueEngine/issues/291) | 1 Tick 中に Trigger を通過した場合の Enter／Exit と通常接触の重複を検査。従来動作も選べる |
| 2 | [#292 Script・描画](https://github.com/tochouseito/CueEngine/issues/292) | ライトと線の値、Material Slot、Model を指定。複数の対象を取り違えず、転送待ちと失敗を区別する |
| 2 | [#293 InputManager](https://github.com/tochouseito/CueEngine/issues/293) | プレイヤー別に再割り当てを復元。ポインターの座標とリセットを伝え、UI 消費済み入力を漏らさない |
| 2 | [#294 Effect](https://github.com/tochouseito/CueEngine/issues/294) | 実行中の定義変更と完了通知を扱い、ループ・停止・破棄で通知が重複しない |

### 既存の後続 Issue に引き継ぐ内容

- [#277](https://github.com/tochouseito/CueEngine/issues/277) の検証例には `Cue.RotateCube.NativeCppAuthoring` を使う。Editor の照会だけで選択、未保存状態、履歴が変わらないことも検査する。計測結果を収集する場合は未採取の GPU サンプルをゼロと扱わない。
- [#275 の境界](M26-01-Module-Boundaries.md) に従い、[#278](https://github.com/tochouseito/CueEngine/issues/278) と [#279](https://github.com/tochouseito/CueEngine/issues/279) では基礎型やメモリ所有権を移す。保存先、編集履歴、Cook と配布処理の責務は各 Host とツールに残す。
- [#280](https://github.com/tochouseito/CueEngine/issues/280) では型・参照 ID、単位、既定値、保存規則を引き継ぐ。Prefab の元定義と個別変更の差分・適用・取消は別途設計する。
- [#281](https://github.com/tochouseito/CueEngine/issues/281) では同じサンプルを移行前後で実行し、未保存と空セーブ、入力の消費、コールバック順、非同期参照の寿命、例外・診断の扱いを比較する。
- [#282](https://github.com/tochouseito/CueEngine/issues/282) は配置済み UI と表の連携、[#283](https://github.com/tochouseito/CueEngine/issues/283) は材質の視覚編集、[#284](https://github.com/tochouseito/CueEngine/issues/284) は再取り込みと差分 Cook、[#285](https://github.com/tochouseito/CueEngine/issues/285) は状態遷移・Blend Tree、[#286](https://github.com/tochouseito/CueEngine/issues/286) は個別再生の識別・状態・停止と Scene 切り替え時の回収を扱う。
