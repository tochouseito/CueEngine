# 製品 App でのデータと機器の扱い

## 配布と再ビルド

起動 Scene と Shader は `Content/Assets.cuepak` に収録します。製品 App は Scene の Asset ID と Cook 済みの Shader Key を使用します。制作時の Scene、HLSL、DXC を製品フォルダへ追加しても、不足したデータを補うことはできません。旧形式の製品フォルダを使っている場合は元のプロジェクトから App を再ビルドしてください。

形状と剛体の設定は Scene または共有 Prefab に保存します。同じ Prefab から複数のオブジェクトを生成すると、各インスタンスは独立した Jolt Body を持ちます。メッシュ形状には静的なモデルが必要です。骨格とアニメーションの参照は `AssetPack::read_skeleton(modelId)` と `read_clip(modelId, clipName)` で取得できます。Clip は参照先の骨格を保持します。モデルをすでにロードしている場合は `mesh.skin()` から参照すると再読込を避けられます。

## 文字列

ゲームの表示言語は Editor の表示言語と独立しています。Inspector で割り当てたアイテム名表を `open_table` で開きます。以下はスクリプトの実行中に使う例です。

```cpp
cue::GameLocalization labels(open_table(m_names));
labels.set_language(cue::GameLanguage::English);
const auto label = labels.text("item.iron_sword.name", "Unknown item");
```

既定の言語は日本語です。英訳がなければ日本語に戻り、行がなければ指定した代替文を使います。代替文を省略した場合はキーを表示します。無効な表や実行中の World と一致しない参照はスクリプトのエラーになります。

## 固定幅フォント

プロジェクトの Content 内に `.cuefont` と同じディレクトリの `.a8` を置きます。下記の例は U+0041 と U+0042 の 2 文字です。1 画素 1 バイトの被覆率を左上から行ごとに並べ、文字コード順に連結します。この例のファイルサイズは 256 バイトです。

```ini
formatVersion=1
assetId=81a7ab78-45ac-4c1e-83b8-17ac5e709ed3
source=Alphabet.a8
first=65
count=2
width=8
height=16
```

`AssetKind::Font` の ID を `AssetPack::read_font` に渡します。`BitmapFont::glyph(U'A')` の結果はフォントが所有する領域です。範囲外は空になります。字形の各辺は 1〜4,096 画素、全字形は合計 64 MiB までです。サロゲートの範囲を含めることはできません。

## 短い動画

`.cuevideo` と同じディレクトリに、上から下・パディングなしの BGR24 連番を連結したファイルと、ヘッダなしのリトルエンディアン PCM16 を置きます。ステレオの場合は左右を交互に記録します。

```ini
formatVersion=1
assetId=2e6e88c2-1900-4ad9-be5e-000000000006
picture=Intro.bgr
audio=Intro.pcm
width=320
height=180
fps=30
frameCount=90
sampleRate=48000
channels=2
```

映像は各辺 1〜8,192 画素、毎秒 1〜240 フレーム、音声は 8,000〜192,000 Hz のモノラルまたはステレオです。サンプルレートが FPS で割り切れ、映像と音声の長さが完全に一致する必要があります。非圧縮で全量をメモリに読み込むため、1 本の合計を 256 MiB に制限しています。MP4 のコンテナや圧縮コーデックの取り込みは対象外です。

1. `AssetKind::Video` の ID を `AssetPack::read_video` に渡し、`format()` に合わせて出力を用意します。
2. `VideoPlayback::start` で開始し、音声出力の再生位置を 0 にリセットします。
3. `read_audio` で PCM を先読みして出力先へ提出します。戻り値はチャンネルをまとめた PCM フレーム数です。
4. `present` に音声機器が実際に再生した PCM フレーム数と幅 × 高さ × 4 バイトの領域を渡します。新しい映像フレームを取得した場合だけ、呼出側が RGBA8 を表示用 Texture に転送します。
5. 自然終了時は `Ended`、途中停止は `stop` で `Stopped` になります。どちらも Clip の参照を解放します。提出した音声や描画用リソースの停止と回収は出力側が行います。

新しいフォントまたは動画を収録した Pack は `CUEPACK8` になります。これらの素材は Asset ID から呼び出せるよう Pack に含め、起動時には索引だけを確認します。

## 出力と入力

- `IAudioSystem::select_output` へ Windows のオーディオエンドポイント ID を UTF-8 で渡します。空文字列でシステムの既定に戻ります。交換成功時に旧音源の再生を終了し、各 Bus の音量を維持します。切替は同期処理なので音声スレッドのコールバックでは使えません。
- Windows で物理機器別の入力が必要な場合は Window の所有スレッドで `WindowsGameInput::enable_device_input(hwnd)` を呼びます。通常の Message を `handle` に渡し、前面の `WM_INPUT` には既定処理を継続します。`take_frame()` の通常入力と `take_device_frames()` の機器別入力は別々に取得できます。接続ごとに ID が割り当てられ、切断は 1 回だけ通知されます。Window を破棄する前に `disable_device_input()` を呼びます。
