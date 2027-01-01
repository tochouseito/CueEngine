# M30-01・02　Prefab の事前生成、貸出と初期化

[Issue #328](https://github.com/tochouseito/CueEngine/issues/328) の C++ 契約。1 個の Prefab から生成した Scene Instance 全体を 1 枠と数える。子が 3 個あっても消費する枠は 1 個。

## 所有者と寿命

- [create_prefab_pool](../Source/SceneRuntime/Public/SceneRuntime/PrefabInstantiation.h) が定義を値で保持する。初期生成と増設はどちらも既存の `instantiate_prefab` を使う。通常の生成と破棄も引き続き利用できる。
- [ObjectPool](../Source/Runtime/Public/Runtime/ObjectPool.h) は一つの World に属し、各 Instance の貸出と破棄を管理する。実行は World の Owner Thread に限る。生成・取得・回収・プール破棄は World の構造変更が可能な時点で行う。`release()` は更新、走査、衝突通知からも要求できる。停止処理や返却処理への再入はできない。
- 貸出中も Entity の追加、個別破棄、Instance の直接破棄はできない。借りた Component のポインターは返却や構造変更をまたいで保持しない。後から利用する場合は `ObjectLease` を保存し、毎回 `resolve` で検証する。
- プールを破棄すると貸出中を含め全枠を回収する。World を先に停止した場合は World が実体を回収し、プールへの以後の要求は失敗する。

## 容量と状態

`initialCapacity` は作成時に用意する個体数で、0 なら初回取得まで作らない。`growth` は増設単位。`maxCapacity` は正の上限で、最後の増設は残り枠数で切り詰める。固定容量では初期数と上限を同じ値にして `growth` を 0 にできる。

| 操作 | 状態の変化 | World からの見え方 |
|---|---|---|
| 初期生成・増設 | 待機中 | 非アクティブを含む列挙からも除外 |
| `acquire()` | 待機中 → 使用中 | 生成時の各 Entity の Active 設定で公開 |
| `release(lease)` | 使用中 → 返却待ち | Instance と全 Entity の世代を進め、検索・操作・再貸出を停止 |
| `collect_returns()` | 返却待ち → 待機中 | 生成時の値と親子参照を復元し、次の取得まで非公開 |

返却待ちは上限に含める。待機枠がなく上限に達した場合は `ObjectPool.exhausted` を返す。増設途中で失敗した場合は追加分だけを取り消し、生成元のエラーを返す。回復可能な失敗は再試行できる。World が終端失敗に入った場合は World の停止処理で全体を回収する。

`statistics()` の `capacity` は `available + inUse + pending` に一致する。`expansions` は初期生成を除く増設成功回数、`exhaustions` は上限による取得拒否回数。

## 貸出ごとに初期化する状態

[#329](https://github.com/tochouseito/CueEngine/issues/329) では初回の実体化が終わった時点を基準にする。各枠に `ecs::Prototype` で Component の値を保存し、Entity の格納枠、Object ID、読み取り専用の共有アセットは再利用する。貸出ごとに別の初期位置や速度が必要な場合は、取得後に設定する。

| 対象 | 返却から次の貸出までの扱い |
|---|---|
| Transform・階層 | Local、親、Active を復元。親、カメラの経路・注視先など同じ個体内の参照は新世代へ結び直す。メインカメラの選択は解除する。 |
| Component | 追加した型を除き、削除した型も復元する。独自 Component のコピーが共有する可変データは自動で複製されない。 |
| Script | 保存した設定値から次の貸出専用の Script を作り、開始・有効化する。旧 Script は無効化・停止・破棄し、購読と未完了要求を回収する。前の HP などの実行時変数は持ち越さない。 |
| 物理 | Jolt の実体と接触履歴を回収し、初期速度から再開。同じ相手との接触も新たな Enter として扱う。 |
| 描画・アニメーション・Effect | 色の上書き、再生時間、パラメーター、未処理イベントを初期状態に戻す。描画用の粒子識別子には新世代を使う。 |
| 音声 | AudioSource の再生状態と音量を復元。Script・Effect の単発音は貸出の停止通知で読込待ち・再生中ともに取り消す。Script ABI 38 ではイベント購読者が鳴らした音もその購読者に属する。旧 ABI は外側の呼び出し元を使う。 |

`release()` はその場で旧世代を無効にする。実行中のコールバックが戻るまで Component を書き換えない。World の構造確定時または `collect_returns()` で各システムが旧世代の処理を終了する。値の復元に失敗した場合は途中の個体を貸し出さない。

独自の非同期処理では `World::pool_stop_token()` で停止を監視し、結果を反映する前に Owner Thread で元の `ObjectLease` を `resolve()` する。停止通知から World を操作しない。

## 利用例

```cpp
// World の構造変更境界で一度だけ作り、所有者に保持する
auto created = cue::create_prefab_pool(prefab, world, {.initialCapacity = 8, .growth = 4, .maxCapacity = 32});
if (!created.has_value())
{
    return cue::Result<void>::failure(*created.try_error());
}
auto pool = created.take_value();

auto acquired = pool->acquire();
if (!acquired.has_value())
{
    return cue::Result<void>::failure(*acquired.try_error());
}
const auto lease = acquired.take_value();
// 使用中は lease.instance から World::find_by_id で個々の Entity を解決できる

auto released = pool->release(lease);
if (!released.has_value())
{
    return released;
}
// 利用側の後処理を終えた境界でまとめて再貸出を許可する
return pool->collect_returns();
```

## Inspector と CueRuntime

[#330](https://github.com/tochouseito/CueEngine/issues/330) では Script に公開した `PrefabRef` と
初期数、増設数、上限の整数を Inspector で編集する。通常の Scene のプロパティとして保存し、Cook 時も Prefab の参照をたどる。
[PrefabPool](../../Samples/PrefabPool/README.md) は 1 個のルートを持つ Prefab を二つの位置に配置する例。

- Script ABI 39 の `PreparePool` は Scene インスタンスが所有する。依存アセットを準備し、更新境界で初期数を生成してから Ready を返す。
- `TryAcquire` は空きがなければ無効な GameObject を返す。上限未満なら次の更新境界で返却を回収し、不足分を増設する。
- `ReturnToPool` が成功すると同じ更新内でも古い世代は無効になる。`DisposePool` または所有 Scene のアンロードでプールを破棄する。
  同じ定義を複数回読み込むとプールは別々になり、依存アセットは参照中の Scene 間で共有する。

## 検証範囲

`Cue.Scene.ObjectPool` で複数定義、上限、誤返却、古い世代、初期生成と増設の失敗、World のメモリ予算、親子とカメラの内部参照、停止順を検証する。

`Cue.Runtime.Physics` は衝突、`Cue.Script.Runtime` は開始・更新からの返却、購読、旧世代の非同期処理、`Cue.Audio.Endpoints` は無音の実機再生と停止を検証する。
`Cue.GameRuntime.SceneStreaming` は複数 Scene 間の共有、最後の解放、履歴の上限到達時の失効順を検証する。

## TracyX での観測

[#331](https://github.com/tochouseito/CueEngine/issues/331) の [計測サンプル](../Tests/Performance/PrefabLoad/README.md)
では、通常の生成・破棄と事前生成済みプールを同じ出現列で比較する。
`GameSession.Update` が 1 回の更新時間、直後の `CuePool1` メッセージが使用中・待機中・返却待ちと増設・枯渇の集計を示す。
通常の生成は非同期であるため、[計測結果](../../Docs/Research/M30-ObjectPool/README.md) には出現待ちと全件回収までの時間も残す。

アンロード後の `Cancelled` はチケット番号と要求元の世代のみ保持する。最初の動的読み込みで履歴を 256 件分確保する。
進行中の要求と履歴を合わせた上限は従来と同じ。上限に達しても、生存中の実体や進行中の要求は追い出さない。
新たな要求を受け付けた時点で、終了済みの最も古い番号を失効させる。
