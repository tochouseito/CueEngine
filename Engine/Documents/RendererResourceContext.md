# Renderer の依存 Context と View 管理

関連 Issue: #40、#42、#47、#69

同期・再利用契約の更新: #90、#91、#97、#99

`DX12Backend` は Device、DescriptorAllocator、ViewManager、PipelineManager、CommandPool、QueuePool、ResourcePool を所有する。
生成が完了してから、非所有の `DX12ResourceContext` と `DX12ExecutionContext` を公開する。
Context は型付き Getter で参照を渡し、Object の生成・破棄や Global 登録を行わない。

- ResourceContext は Device、ViewManager と PipelineManager を参照する。SwapChain と FrameGraph の生成に使う。
- ExecutionContext は CommandPool と QueuePool を参照する。Graph の記録と提出に使う。
- Pass 記録中の Command と Resource 表は `DX12FrameGraphRecordContext` にまとめる。参照先は記録中だけ有効とする。
- Frame 数、Clear 色、追加 Pass Callback は `DX12MainFrameGraphConfig` にまとめる。
- 枠数と借用 RTV の論理 Handle は `DX12FrameGraphFramesConfig` にまとめる。

利用者は Backend の停止前に停止・破棄する。Context のコピーも停止時に失効する。
Context は依存先の Thread 契約を変更せず、Host は Render 処理を停止してから Backend を停止する。
低水準の Device、Allocator、ViewManager の生成では必要な依存を直接渡し、生成時の循環参照を作らない。

## FrameGraph の Command 記録

Pass は `FrameGraphContext` に記録し、Queue の選択、Barrier、提出、Queue 間の Fence 待機を Graph に任せる。提出前に中止する場合は未提出の Lease を返す。提出後は完了を確認してから Allocator と Frame の資源を再利用する。

- `copy_upload_buffer` は宣言済みの CopyDestination に指定範囲を転送する。転送元と `bind_external_buffer_srv` の入力は Graph 外の所有者が状態を管理し、提出完了まで保持する。
- `bind_mesh` の `Page` 指定は VB の先頭を使い、各描画の BaseVertex を適用する。`Mesh` 指定では VB をずらして頂点 ID を Mesh 基準にするため、直接描画の BaseVertex は 0 にする。どちらも IB は Page 基準で扱う。必要な頂点属性は PSO の入力から決める。
- `execute_indirect` は引数と件数を IndirectArgument の読取として宣言した場合に限り記録できる。Root 0 の定数と描画引数を合わせた Stride、両方の Offset と最大件数を検証する。DX12 は Command Signature を PSO と一緒に保持する。間接実行後の Root 0 は通常描画の前に設定し直す。
- Descriptor Heap を切り替えると、以前の Heap を参照していた Table の設定は失効する。Material、環境 Cube と任意の Sampler は同時に設定し、Frame がその世代を保持する。

`Cue.Renderer.DX12.MainFrameGraph` では Copy Queue から Graphics Queue へ間接引数を渡し、直接描画と間接描画を左右に並べた BackBuffer の色を検証する。無効な範囲や Queue の拒否、Compute Dispatch と表示用の全画面描画も同じ Graph で確認する。

## ResourcePool が所有する View

`IBackend::get_resource_pool()` の `create_buffer_view()` と `create_texture_view()` が所有 Resource の世代を検証し、成功時だけ `GpuViewHandle` を返す。Handle は Resource、用途、Pool 内で再利用しない View ID を持つ。
`DX12ViewManager` は CBV、SRV、UAV に共通の Shader-visible Heap を使う。RTV、DSV と ImGui の Heap はそれぞれ独立する。

- Buffer の範囲は Byte 単位で指定する。CBV は先頭とサイズを 256 Byte 境界に合わせ、最大 64 KiB とする。SRV と UAV は Raw、Structured、R32Uint、R32Sint、R32Float を指定できる。
- Texture は Resource の Format と用途を検証して Mip と Slice を選択する。Texture2D は生成時に Shader 読み取りを許可した場合だけ SRV を作れる。
- 記録時は Resource を `acquire()` し、DX12 側で同じ Lease と View を `borrow_view()` に渡す。UAV、RTV、DSV には Write が必要。提出後は Lease に `mark_submitted()` で完了点を登録してから Lease を返す。
- `release_view()` は同じ Resource に対する全 Lease の返却と全 Queue の完了を確認する。未完了なら後で再試行し、確認失敗なら Error を呼び出し元に返す。すべての View を返却してから Resource を `retire()` する。

### 名前と Frame 枠

`register_resource_name(handle, "Camera", frameIndex)` と `register_view_name(view, "Camera", frameIndex)` で既存の Handle を任意に登録できる。
`find_resource("Camera", frameIndex)` と `find_view("Camera", frameIndex)` は一致する枠の非所有 Handle を返す。単体の既定は枠 0 とする。
複数枠では必要な個数の Resource と View を作成してから個別に登録する。検索で枠の剰余や待機を行わない。名前を付けなくても既存の生成・借用経路を使える。

- 名前は Pool が複製する。同じ Pool 内の Resource と View は別の索引を持つため、同じ名前と枠を共有できる。
- 1 Handle につき登録は 1 件とする。同一の索引で名前と枠が重複する登録、空の名前、埋め込み NUL は拒否する。
- 検索は所有権を移さない。取得した Handle にも `acquire()` と `borrow_view()` の世代・排他検証が適用される。
- View は返却成功時、Resource は退役成功時に登録を外す。GPU 完了を待つ実体が残っていても、退役した名前は再利用できる。返却や退役を拒否した場合は登録を維持する。

### UAV の Clear

`DX12ViewManager` は UAV ごとに Backend の `CpuView` と `ShaderView` から 1 枠ずつ予約する。
非可視の CPU 側で UAV を作成し、同じ Descriptor を Shader 可視側へ複製する。片方の確保に失敗した場合は両側の空き容量を元に戻す。
View の寿命で両枠をまとめて管理する。ImGui 用 Heap は借用しない。

`DX12GpuCommandContext::clear_uav_uint()` は整数・Raw・Structured、`clear_uav_float()` は浮動小数点・正規化形式を受け付ける。
どちらも記録中の Graphics または Compute と、同じ Device 上の対象 Resource の未提出 Write Lease が必要になる。
Resource の全 Subresource が `COMMON` の独立した記録区間で呼び出す。全体を `UNORDERED_ACCESS` へ遷移し、View の範囲だけをクリアして全体を `COMMON` に戻す。
Heap の切り替えを伴うため後続の描画では Heap と Descriptor Table を設定し直す。FrameGraph が状態や Bind を追跡している Pass の途中では呼び出さない。
提出後は完了点を Lease に登録する。

## FrameGraph と SwapChain が直接管理する View

独自の View を持つ内部 Pool は Manager の指定を省略できる。その場合は Pool 経由の View 生成を拒否する。
外部 Resource の Owner は最終 GPU 利用まで実体を維持し、利用者が GPU 完了後に直接 Manager へ View を返却する。
外部 Texture は Slot を先に予約し、描画枠の GPU 完了後にその枠の Slot へ View を書き込む。
SwapChain の Back Buffer にも同じ View 生成 API を使い、Graph はその RTV を借用する。

停止順は Render 処理、Graph、SwapChain、Pool、PipelineManager、ViewManager、DescriptorAllocator、Device とする。
Pool の Lease が残る異常停止では既存の共有状態が Native Object と Heap を保持するが、Context からの再取得は許可しない。

## Queue と提出の完了点

`DX12QueuePool` は Graphics 1、Compute 4、Copy 4 個の Queue を生成する。同じ種類でも Queue ごとに独立した Fence Timeline を持つ。

- `IQueueContext::identity()` は Timeline の識別子を返す。Completion が Fence を保持する間は同じ Timeline の識別子として使える。識別子自体は非所有であり、Queue の借用や寿命を延長しない。
- `latest_fence_value()` は Engine の tracked submit または signal が正常発行した最新値を Thread-safe に取得する。Native Queue への外部提出は含まれないため、外部提出の完了点が必要な場合はその後に Engine の Signal を発行する。
- `ICommandCompletion::queue_identity()` と `fence_value()` は、その提出と同じ排他区間で発行した Timeline と値を返す。Graph の依存待機では保持中の Queue の識別子を照合し、この値を使う。提出直後に同じ作業のための Signal を追加しない。
- 識別子と値が 0 の場合は未対応または未設定であり、有効な依存点として扱わない。異なる Timeline の Fence 値を大小比較して提出順を判断しない。

Completion は Queue Lease と独立して Native Fence と Device の寿命を保持する。Queue 間の GPU 待機には引き続き生存する Queue Lease が必要であり、呼出側が循環依存を防ぐ。
Signal 失敗後に GPU 投入済みの可能性がある場合は、単なる失敗として Resource を解放せず既存の Fatal 契約に従う。

`SharedCommandCompletion` は一つの提出 Token を複数の Resource と Graph の返却 Token で共有する補助である。Wrapper は提出前に確保し、成功した提出 Token を `set()` で一度だけ登録してから公開する。公開後に Token を差し替えない。未設定では完了を返さず、`wait()` は InvalidState を返す。

## CommandPool の容量と再利用

`DX12CommandPool` は Graphics、Compute、Copy の Context 数がそれぞれ 0 の状態から始まる。利用時に必要な種類の Allocator と Command List を一組ずつ生成し、種類ごとの総保持数は最大 32 である。Frame ごとに 32 個を追加する方式ではない。

`acquire()` の順序は以下とする。

1. CPU に借用されていない完了済み、または未提出の Slot を Reset して再利用する。
2. 再利用可能な Slot がなく、総保持数が 32 未満なら一組を生成する。
3. 32 到達時に返却済みの GPU 未完了 Slot があれば、Pool 内の提出順で最古を選び予約する。
4. Pool Mutex を解放してその Slot の Fence を CPU で待ち、完了後に停止・Fatal 状態を再検証して貸し出す。

待機する Slot は内部的に予約されるため、別の `acquire()` が同じ Allocator を Reset しない。待機中も他の Slot の提出と Lease 返却は進められる。
全 Slot が CPU 借用中の場合は `DX12CommandPool.acquire.capacity.borrowed` の InvalidState を即座に返す。CPU Lease の返却を同じ Thread で待つ循環を作らない。
GPU 完了前の Allocator Reset は行わず、Device Lost や完了を証明できない失敗では Fatal 状態へ移る。

## ResourcePool の非待機借用と安全待機借用

`acquire()` は従来どおり非待機であり、CPU Lease または GPU 利用との競合に InvalidState を返す。Read 同士は共有でき、Write は排他である。

`acquire_wait()` は GPU 利用との競合だけを CPU で完了待機する。FrameGraph の常駐 Default Resource の連続更新や、Upload 領域へ CPU が書き直す入口に使う。

- active な CPU Writer、または Write 要求に対する active CPU Reader が残る場合は待たずに `active_conflict` を返す。
- GPU の Read と Write、または Write と後続 Read が競合する場合は、保持した Completion の完了を Pool Mutex 外で待つ。
- 待機中は Resource の非所有 Pointer を持ち出さず、Completion の共有所有だけを保持する。
- 待機後に Pool 停止、退役、Handle の世代と Pool 所属、CPU 競合を再検証する。古い Resource を新しい世代として借用しない。
- 待機失敗を呼出側へ返し、完了を確認できない Resource の CPU 上書きや解放を許可しない。

この入口は安全な CPU 待機経路であり、Queue 間の依存を GPU 側の Wait に置き換える機能ではない。Resource State 遷移と Queue 依存の配置は引き続き FrameGraph または呼出側が管理する。
Upload の CPU 書込みは必ず排他の Write Lease で行い、借用期間が終わる前に対応する GPU 提出 Completion を登録する。Default だけに待機規則を限定して Upload の利用中上書きを許可しない。

## 製品 Texture の CPU バッファと GPU 転送

AssetPack の DDS はヘッダと全 Mip の配置を検証し、位置指定 I/O で確保した `MemoryBuffer` を `TextureData` に移す。コピーした `TextureData` は同じ領域を共有し、最後の参照が外れると共通予算へ返す。I/O 中に取消された場合は完了を確認してから返す。編集中の画像や借用入力からデコードした画像は `TextureData` 内の所有配列を使い、描画側はどちらも `mip_bytes()` で参照する。

GPU 転送は DX12 のフットプリントに合わせて各行を Upload 領域へコピーし、Fence 完了まで Upload 領域を保持する。DDS の CPU バッファ、DX12 の Upload／Default Resource、SDK が内部で確保する領域は、それぞれの所有者が回収する。#158 の DDS 移行で共通 CPU 予算に含めるのは、Pack から読み込んで共有する元データの範囲。

## 製品 App のアセット先読みと常駐量

Game Script は `prefetch_asset(id, kind)` で、現在の Scene が後で使う Asset ID を先読みできる。同じ ID に `request_asset(id, kind)` が来ると、同じ処理を共有し、未開始なら通常要求へ昇格する。どちらのハンドルにも `asset_status()`、`cancel_asset()`、`release_asset()` が使える。Scene Instance の破棄でその Scene のハンドルをすべて返す。最後の利用者が外れた保留 I/O は、取消を通知して完了後に回収する。起動 Scene の外から指定する Texture は `.png.cuemeta` の `includeInPackage=true` で Pack に収録できる。

`GameStartup.cueapp` の任意設定は以下のとおり。既存の配布設定で省略した場合は既定値を使う。

| Key | 既定値 | 意味 |
|---|---:|---|
| `streamingMaxQueued` | 256 | 未開始要求の上限。読込 Worker は一つ。通常要求は満杯時に未開始の先読みを退避できる |
| `streamingCpuCacheMiB` | 64 | Manager が再利用のために保持する CPU Asset の上限。0 は Cache 所有を無効化する。Scene などが使用中の参照は維持する |
| `streamingGpuTextureMiB` | 256 | 現在の Material 世代と再利用用 Texture の Default Heap 予約量上限。0 は Texture を割り当てない |

CPU Cache は古い利用順で保持を解除する。GPU では現世代の描画で必要な Texture を優先し、余った容量にだけ再利用用 Texture を残す。予算を超えた動的 Texture は既定 Material で描画する。Texture の組合せが変わるまで同じ更新を毎 Frame 繰り返さない。提出済み Frame と Copy Fence が保持する旧 GPU 世代は完了後に解放するため、切替中には GPU 常駐量が一時的に現世代の上限を超えることがある。

`asset_status()` の `Ready` は CPU 側の状態を表す。`set_base_color_texture()` を呼んだ後も、GPU への転送と Fence 完了までは既定の Material で描画する。
