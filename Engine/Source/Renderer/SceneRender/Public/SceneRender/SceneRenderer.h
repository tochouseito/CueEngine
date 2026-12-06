#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <Assets/TextureData.h>
#include <FrameGraph/FrameGraph.h>
#include <Math/Vector3.h>
#include <Math/Vector4.h>
#include <RenderData/RenderScene.h>

namespace cue
{
class IBackend;
class MeshData;

/// @brief GPU Texture の現行世代が設定予算を超える要求を表す診断
inline constexpr std::string_view k_textureBudgetError = "SceneRenderer.texture_budget";

/// @brief Scene Renderer の二番目の描画結果を読む Pass と共有する資源名
inline constexpr char k_secondaryViewColor[] = "SecondaryViewColor";

/// @brief 主 View に重ねるワールド空間の線分。色は表示用 RGBA
struct SceneDebugLine final
{
    math::float3 start;
    math::float3 end;
    math::float4 color;
};

inline constexpr std::size_t k_maxSceneDebugLines = 4096;

/// @brief 同じ Snapshot から必要な描画だけを作る。補助 Camera を指定しなければ本来の Camera を使う
struct SceneRenderViews final
{
    bool isPrimaryVisible = true;
    bool isSecondaryVisible = false;
    std::optional<RenderCameraData> primaryCamera;
    std::vector<SceneDebugLine> debugLines;
    bool isWireframe = false;
    // 同じ Frame の SceneRenderSnapshot::objects の位置
    std::optional<std::size_t> outlinedObject;
};

/// @brief Main Graph の既定 Clear を使う構成と、ビュー内で Clear する構成を指定する
struct SceneRenderPassOptions final
{
    bool hasSecondaryView = false;
    bool shouldClearPrimaryColor = false;
    bool enablePrimaryDebug = false;
};

/// @brief Project の永続 Mesh ID と、その ID に登録する不変の CPU Geometry
struct SceneMeshDesc final
{
    std::string assetId;
    std::shared_ptr<const MeshData> mesh;
};

/// @brief Asset ID から GPU Material へ解決する描画入力。Texture は UUID と内容で再利用する
struct SceneMaterialDesc final
{
    std::string assetId;
    std::array<float, 4> baseColor{1.0f, 1.0f, 1.0f, 1.0f};
    std::shared_ptr<const TextureResource> texture;
};

/// @brief Frame ID に対応する所有 Snapshot と、Graph へ注入する MeshPass の生成を管理する
/// Backend より先に停止する。Main の publish と Render の render_frame は内部で同期する
/// create_pass / discard_pending / shutdown は CPU / GPU を静止した Owner Thread で呼ぶ
class ISceneRenderer
{
  public:
    /// @brief Graph の停止後に GPU Mesh の新規利用を止める
    virtual ~ISceneRenderer() = default;
    /// @brief Snapshot と Mesh 所有の複製を禁止する
    ISceneRenderer(const ISceneRenderer &) = delete;
    /// @brief Snapshot と Mesh 所有の複製を禁止する
    ISceneRenderer &operator=(const ISceneRenderer &) = delete;
    /// @brief Owner Thread で描画定義の世代を置き換える。空なら既定 Material だけに戻す
    /// 変更した GPU 資源の転送完了まで待つ。失敗時と公開済み Frame は旧世代を保持する
    [[nodiscard]] virtual Result<void> set_materials(std::span<const SceneMaterialDesc> a_materials) = 0;
    /// @brief Owner Thread で Project Mesh を置き換える。初期化時に登録した Cube は保持する
    /// 転送完了まで待ち、失敗時と公開済み Frame は旧世代を保持する
    [[nodiscard]] virtual Result<void> set_meshes(std::span<const SceneMeshDesc> a_meshes) = 0;
    /// @brief Owner Thread で Project Mesh と Material を同じ世代として公開する
    /// set_meshes / set_materials と同じ寿命契約を持ち、いずれかの転送に失敗すると旧世代を維持する
    [[nodiscard]] virtual Result<void> set_assets(std::span<const SceneMeshDesc> a_meshes,
                                                 std::span<const SceneMaterialDesc> a_materials) = 0;
    /// @brief Owner Thread で次の Material 世代の Copy を提出する。入力の借用は呼出中だけ
    /// 同時に一件だけ準備できる。set_* と交差させず、次の世代は poll_material_update が公開する
    [[nodiscard]] virtual Result<void> begin_material_update(std::span<const SceneMaterialDesc> a_materials) = 0;
    /// @brief Owner Thread で Copy Fence を待たずに照会し、完了した新世代を次の Frame から公開する
    /// true は公開済みまたは未要求、false は転送中。失敗時は従来の世代を維持する
    [[nodiscard]] virtual Result<bool> poll_material_update() = 0;
    /// @brief Main から採用 Frame の描画値を一度だけ渡す。最大 64 未消費 Frame を保持する
    [[nodiscard]] virtual Result<void> publish_frame(std::uint64_t a_frame, SceneRenderSnapshot a_snapshot,
                                                    SceneRenderViews a_views = {}) = 0;
    /// @brief 同じ Frame の Snapshot を選択し、記録 Callback 復帰後は取消・失敗でも回収する
    /// Callback は同じ Thread で Graph を実行する。再入・並行 render_frame は禁止する
    [[nodiscard]] virtual Result<void> render_frame(std::uint64_t a_frame,
                                                    const std::function<Result<void>()> &a_record) = 0;
    /// @brief FinalColor と必要なら二番目の描画先へ描く Pass を登録する。失敗した Graph は破棄する
    [[nodiscard]] virtual Result<void> add_passes(FrameGraph &a_graph, SceneRenderPassOptions a_options = {}) = 0;
    /// @brief Frame 排出後の再構成で未消費 Snapshot を破棄する
    [[nodiscard]] virtual Result<void> discard_pending() = 0;
    /// @brief Graph 破棄後に Snapshot を回収して MeshHandle を退役する。繰返し呼べる
    [[nodiscard]] virtual Result<void> shutdown() = 0;

  protected:
    /// @brief Backend の Factory だけが具体 Renderer を生成する
    ISceneRenderer() = default;
};

/// @brief Backend に対応する Scene 描画実装を作り、固定 Asset ID の Cube と既定 Material を転送する
/// 呼出中 Backend を直列利用し、返された Renderer と全 MeshPass を Backend より先に停止する
/// 両方の転送完了後に Renderer を返し、失敗時は途中の登録を停止処理で回収する
[[nodiscard]] Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend);
/// @brief 起動 Scene が取得済みの Cube Geometry と既定 Material を使い、転送完了後に Renderer を返す
/// Geometry は呼出中だけ借用する。nullptr では Cube の GPU 資源を作らず、その ID の描画要求を拒否する
/// 呼出中 Backend を直列利用し、返された Renderer と全 MeshPass を Backend より先に停止する
[[nodiscard]] Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend,
                                                                          const MeshData *a_builtinCube);
/// @brief 起動時に GPU Texture の現行世代の予算を Byte で設定する。0 は Texture を登録しない
/// 旧 Frame と Copy 提出が保持する世代は完了まで残るため、移行中の実使用量は一時的に予算を超え得る
[[nodiscard]] Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend,
                                                                          const MeshData *a_builtinCube,
                                                                          std::uint64_t a_textureBudgetBytes);
} // namespace cue
