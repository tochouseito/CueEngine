#include <ModelImport/ObjImporter.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/AssetCatalog.h>
#include <Assets/ModelAsset.h>
#include <ModelImport/SceneImporter.h>

#include "../Support/FileSystemProbe.h"
#include "../Support/TemporaryFiles.h"

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "OBJ importer test failed at %d: %s\n", __LINE__, #__VA_ARGS__);                       \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

/// @brief 検証用の OBJ と依存を一時 Project だけに作成する
bool write_text(cue::IFileSystem &a_files, const cue::Path &a_root, std::string_view a_name, std::string_view a_text)
{
    auto path = a_root.join(a_name);
    return path.has_value() && a_files.write_all(*path.try_value(), std::as_bytes(std::span(a_text)), true).has_value();
}

/// @brief 全依存の書込み後に Model の最終公開だけを失敗させる
struct FailingModelFile final : cue::tests::FileSystemProbe
{
    using FileSystemProbe::FileSystemProbe;

    /// @brief 新規 Model の Rename を拒否し、依存と一時 File の回収を検証する
    cue::Result<void> rename(const cue::Path &a_from, const cue::Path &a_to) override
    {
        return a_to.extension() == ".cuemodel"
            ? cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, "Probe.model_publish"})
            : FileSystemProbe::rename(a_from, a_to);
    }

    /// @brief 既存 Model の置換を拒否する。Material の保存と復元は実実装へ渡す
    cue::Result<cue::FileSaveOutcome> replace_file(const cue::Path &a_path,
                                                    std::span<const std::byte> a_data) override
    {
        return a_path.extension() == ".cuemodel"
            ? cue::Result<cue::FileSaveOutcome>::failure({cue::ErrorCategory::PlatformFailure, "Probe.model_publish"})
            : FileSystemProbe::replace_file(a_path, a_data);
    }
};

/// @brief 複数 Mesh の範囲、Material／Texture の共有、並び替えと公開失敗時の保全を確認する
int test_multiple_materials()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto &root = fixture.root;
    const auto input = root.join("Grouped.obj");
    const auto model = root.join("Grouped.cuemodel");
    CHECK(input.has_value() && model.has_value());
    const std::string geometry =
        "mtllib Grouped.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nv 0 0 1\nv 1 0 1\nv 0 1 1\n"
        "vt 0 0\nvt 1 0\nvt 0 1\n";
    const std::string body = "o Body\nusemtl 石\nf 1/1 2/2 3/3\nusemtl Wood\nf 4/1 5/2 6/3\n";
    const std::string lid = "o Lid\nusemtl Wood\nf 1/1 2/2 3/3\n";
    const std::string stone = "newmtl 石\nKd 0.5 0.25 1\nmap_Kd Shared.png\n";
    const std::string wood = "newmtl Wood\nKd 1 0.5 0.25\nmap_Kd Shared.png\n";
    CHECK(write_text(files, root, "Grouped.obj", geometry + body + lid));
    CHECK(write_text(files, root, "Grouped.mtl", stone + wood));
    CHECK(write_text(files, root, "Shared.png", "shared fixture"));
    std::size_t next = 0;
    const auto generate = [&]() -> cue::Result<std::string>
    {
        const auto id = ++next;
        return cue::Result<std::string>::success(
            "e7d73027-0000-4000-8000-" + std::to_string(100000000000ull + id));
    };

    FailingModelFile failed(files);
    const auto denied = cue::import_obj_model(failed, root, *input.try_value(), generate);
    CHECK(!denied.has_value() && denied.try_error()->operation == "Probe.model_publish");
    const auto rolledBack = cue::AssetCatalog::load(files, root);
    CHECK(rolledBack.has_value() && rolledBack.try_value()->models().empty() &&
          rolledBack.try_value()->materials().empty() && rolledBack.try_value()->textures().empty());
    const auto filesAfterRollback = files.list_directory(root);
    CHECK(filesAfterRollback.has_value() && filesAfterRollback.try_value()->size() == 3);

    const auto imported = cue::import_obj_model(files, root, *input.try_value(), generate);
    CHECK(imported.has_value() && !imported.try_value()->materialId);
    const auto loaded = cue::read_model_asset(files, *model.try_value());
    CHECK(loaded.has_value() && loaded.try_value()->asset.materialSlots.size() == 2);
    const auto &asset = loaded.try_value()->asset;
    CHECK(asset.meshes.size() == 2 && asset.meshes[0].name == "Body" && asset.meshes[1].name == "Lid");
    CHECK(asset.meshes[0].firstVertex == 0 && asset.meshes[0].vertexCount == 6 &&
          asset.meshes[1].firstVertex == 6 && asset.meshes[1].vertexCount == 3);
    CHECK(asset.meshes[0].submeshes.size() == 2 && asset.meshes[1].submeshes.size() == 1);
    const auto &first = asset.meshes[0].submeshes[0];
    const auto &second = asset.meshes[0].submeshes[1];
    const auto &third = asset.meshes[1].submeshes[0];
    CHECK(first.firstIndex == 0 && second.firstIndex == 3 && third.firstIndex == 6 &&
          first.indexCount == 3 && second.indexCount == 3 && third.indexCount == 3);
    CHECK(first.materialSlotId != second.materialSlotId && second.materialSlotId == third.materialSlotId);
    const auto &slots = asset.materialSlots;
    const auto rock = std::ranges::find(slots, "石", &cue::ModelMaterialSlot::name);
    CHECK(rock != slots.end() && rock->id == first.materialSlotId && rock->materialAssetId);
    const auto catalog = cue::AssetCatalog::load(files, root);
    CHECK(catalog.has_value() && catalog.try_value()->materials().size() == 2 &&
          catalog.try_value()->textures().size() == 1);
    CHECK(std::ranges::all_of(catalog.try_value()->materials(), [&](const cue::MaterialAsset &a_material)
    { return a_material.baseColorTexture == catalog.try_value()->textures().front().assetId; }));
    const auto rockMaterial = catalog.try_value()->material(*rock->materialAssetId);
    CHECK(rockMaterial.has_value());
    const auto rockPath = (*rockMaterial.try_value())->source;
    constexpr std::array<float, 4> edited{0.125f, 0.25f, 0.5f, 1.0f};
    CHECK(cue::set_material_base_color(files, root, rockPath, edited).has_value());
    const std::vector<cue::ModelLodLevel> lodLevels{{6.0f, 0.5f}, {24.0f, 0.125f}};
    CHECK(cue::set_model_lod_levels(files, root, *model.try_value(), lodLevels).has_value());

    const auto generated = next;
    CHECK(write_text(files, root, "Grouped.obj", geometry + lid + body));
    CHECK(write_text(files, root, "Grouped.mtl", wood + "newmtl 石\nKd 0 1 0\nmap_Kd Shared.png\n"));
    const auto kept = cue::import_obj_model(files, root, *input.try_value(), generate);
    CHECK(kept.has_value() && next == generated);
    const auto reordered = cue::read_model_asset(files, *model.try_value());
    CHECK(reordered.has_value() && reordered.try_value()->asset.materialSlots == slots &&
          reordered.try_value()->asset.lodLevels == lodLevels &&
          reordered.try_value()->asset.meshes.front().name == "Lid");
    const auto old = files.read_all(*model.try_value());
    CHECK(old.has_value());
    const auto deniedReimport =
        cue::import_obj_model(failed, root, *input.try_value(), generate, cue::ObjMaterialImport::FromSource);
    CHECK(!deniedReimport.has_value() && deniedReimport.try_error()->operation == "Probe.model_publish");
    const auto unchanged = files.read_all(*model.try_value());
    const auto unchangedCatalog = cue::AssetCatalog::load(files, root);
    CHECK(unchanged.has_value() && *unchanged.try_value() == *old.try_value() && unchangedCatalog.has_value());
    const auto keptRock = unchangedCatalog.try_value()->material(*rock->materialAssetId);
    CHECK(keptRock.has_value() && (*keptRock.try_value())->baseColor == edited);

    const auto refreshed =
        cue::import_obj_model(files, root, *input.try_value(), generate, cue::ObjMaterialImport::FromSource);
    CHECK(refreshed.has_value() && next == generated);
    const auto updated = cue::AssetCatalog::load(files, root);
    CHECK(updated.has_value() && updated.try_value()->models().front().lodLevels == lodLevels);
    const auto newRock = updated.try_value()->material(*rock->materialAssetId);
    CHECK(newRock.has_value() && (*newRock.try_value())->baseColor[1] == 1.0f);

    // V1 の Material は全部の面への既定値だった。複数 Slot へ移行しても通常再 Import では同じ見た目を保つ
    const auto v1 = cue::encode_model_asset(asset.assetId, std::string_view(*rock->materialAssetId),
                                            loaded.try_value()->mesh);
    CHECK(v1.has_value() && files.replace_file(*model.try_value(), *v1.try_value()).has_value());
    const auto migrated = cue::import_obj_model(files, root, *input.try_value(), generate);
    CHECK(migrated.has_value() && next == generated);
    const auto legacyAssignment = cue::read_model_asset(files, *model.try_value());
    CHECK(legacyAssignment.has_value() && legacyAssignment.try_value()->asset.materialSlots.size() == 3);
    CHECK(std::ranges::all_of(legacyAssignment.try_value()->asset.materialSlots,
          [&](const cue::ModelMaterialSlot &a_slot) { return a_slot.materialAssetId == rock->materialAssetId; }));
    const auto conflict = cue::import_obj_model(files, root, *input.try_value(), generate,
                                                 cue::ObjMaterialImport::FromSource);
    // 最初の複数 Material の File が残っている場合は、別内容を同じ Path に上書きしない
    CHECK(!conflict.has_value() && conflict.try_error()->operation == "ObjImporter.material_destination_exists");

    const auto legacyPath = root.join("Legacy.cuemodel");
    const auto legacyInput = root.join("Legacy.obj");
    CHECK(legacyPath.has_value() && legacyInput.has_value());
    const auto shared = cue::encode_model_asset("e7d73027-0000-4000-8000-200000000000",
                                                std::string_view(*rock->materialAssetId), loaded.try_value()->mesh);
    CHECK(shared.has_value() && files.write_all(*legacyPath.try_value(), *shared.try_value()).has_value());
    CHECK(write_text(files, root, "Legacy.obj", geometry + lid + body));
    const auto inherited = cue::import_obj_model(files, root, *legacyInput.try_value(), generate);
    CHECK(inherited.has_value());
    const auto existingIds = next;
    const auto split = cue::import_obj_model(files, root, *legacyInput.try_value(), generate,
                                              cue::ObjMaterialImport::FromSource);
    CHECK(split.has_value() && next == existingIds + 2);
    const auto individual = cue::read_model_asset(files, *legacyPath.try_value());
    CHECK(individual.has_value() && individual.try_value()->asset.materialSlots.size() == 3);
    const auto &splitSlots = individual.try_value()->asset.materialSlots;
    const auto retained = std::ranges::find(splitSlots, "default", &cue::ModelMaterialSlot::id);
    CHECK(retained != splitSlots.end() && retained->materialAssetId == rock->materialAssetId);
    CHECK(splitSlots[0].materialAssetId && splitSlots[1].materialAssetId &&
          splitSlots[0].materialAssetId != splitSlots[1].materialAssetId);
    return 0;
}
/// @brief 一つ目の Part が公開された後で二つ目だけ失敗させる
struct FailingSecondPart final : cue::tests::FileSystemProbe
{
    using FileSystemProbe::FileSystemProbe;

    /// @brief 二つ目の新規 Part の Rename を拒否する
    cue::Result<void> rename(const cue::Path &a_from, const cue::Path &a_to) override
    {
        return a_to.filename() == "Hall.obj-part-0002.cuemodel"
            ? cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, "Probe.part_publish"})
            : FileSystemProbe::rename(a_from, a_to);
    }

    /// @brief 二つ目の既存 Part の更新を拒否する
    cue::Result<cue::FileSaveOutcome> replace_file(const cue::Path &a_path,
                                                  std::span<const std::byte> a_data) override
    {
        return a_path.filename() == "Hall.obj-part-0002.cuemodel"
            ? cue::Result<cue::FileSaveOutcome>::failure({cue::ErrorCategory::PlatformFailure, "Probe.part_publish"})
            : FileSystemProbe::replace_file(a_path, a_data);
    }
};

/// @brief 同じ Mesh 内の分割、配置、共有 Material、再 Import と全体 Rollback を確認する
int test_model_scene()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto &root = fixture.root;
    const auto source = root.join("Hall.obj");
    CHECK(source.has_value());
    const std::string contents = "mtllib Hall.mtl\no Hall\nv 2 3 4\nv 3 3 4\nv 3 4 4\nv 2 4 4\n"
                                 "vt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\nusemtl Floor\nf 1/1 2/2 3/3\n"
                                 "mtllib Hall.mtl\nusemtl Floor\nf 1/1 3/3 4/4\n";
    CHECK(write_text(files, root, "Hall.obj", contents));
    CHECK(write_text(files, root, "Hall.mtl", "newmtl Floor\nKd 0.25 0.5 0.75\nmap_Kd Checker.png\n"));
    CHECK(write_text(files, root, "Checker.png", "texture fixture"));
    std::size_t next = 0;
    const auto generate = [&]()
    {
        return cue::Result<std::string>::success(
            "e7d73027-4000-4000-9000-" + std::to_string(100000000000ull + ++next));
    };
    cue::ModelSceneImportBudget budget;
    budget.maxParts = 2048;
    budget.maxPartVertices = 3;
    budget.maxPartIndices = 3;
    {
        auto limited = budget;
        limited.maxSourceBytes = 10;
        const auto tooLarge = cue::import_model_scene(files, root, *source.try_value(), generate, limited);
        CHECK(!tooLarge.has_value() && tooLarge.try_error()->operation == "SceneImporter.source_budget");
        limited = budget;
        limited.maxDecodedBytes = 64;
        const auto tooDense = cue::import_model_scene(files, root, *source.try_value(), generate, limited);
        CHECK(!tooDense.has_value() && tooDense.try_error()->operation == "SceneImporter.decoded_budget");
        limited = budget;
        limited.maxParts = 1;
        const auto tooMany = cue::import_model_scene(files, root, *source.try_value(), generate, limited);
        CHECK(!tooMany.has_value() && tooMany.try_error()->operation == "SceneImporter.part_budget" && next == 0);
    }

    FailingSecondPart failing(files);
    const auto rejected = cue::import_model_scene(failing, root, *source.try_value(), generate, budget);
    CHECK(!rejected.has_value() && rejected.try_error()->operation == "Probe.part_publish");
    const auto clean = files.list_directory(root);
    CHECK(clean.has_value() && clean.try_value()->size() == 3);

    // 同じ Library の参照が繰り返されても、実 File として読むのは一度だけ
    cue::tests::FileSystemProbe recorded(files);
    unsigned libraryReads = 0;
    recorded.onOpen = [&](const cue::Path &a_path)
    {
        if (a_path.filename() == "Hall.mtl")
        {
            ++libraryReads;
        }
    };
    const auto imported = cue::import_model_scene(recorded, root, *source.try_value(), generate, budget);
    CHECK(libraryReads == 1);
    CHECK(imported.has_value() && imported.try_value()->name == "Hall" && imported.try_value()->parts.size() == 2);
    const auto catalog = cue::AssetCatalog::load(files, root);
    CHECK(catalog.has_value() && catalog.try_value()->materials().size() == 1 &&
          catalog.try_value()->textures().size() == 1 && catalog.try_value()->models().size() == 2);
    const auto &material = catalog.try_value()->materials().front();
    const auto &parts = imported.try_value()->parts;
    std::array<cue::Path, 2> partPaths;
    std::vector<std::array<float, 3>> triangles;
    for (std::size_t index = 0; index < parts.size(); ++index)
    {
        const auto asset = catalog.try_value()->model(parts[index].meshId);
        CHECK(asset.has_value());
        partPaths[index] = (*asset.try_value())->source;
        const auto loaded = cue::read_model_asset(files, partPaths[index]);
        CHECK(loaded.has_value() && loaded.try_value()->mesh.positions().size() == 3 &&
              loaded.try_value()->mesh.indices16().size() == 3 && loaded.try_value()->asset.materialSlots.size() == 1 &&
              loaded.try_value()->asset.materialSlots.front().materialAssetId == material.assetId);
        const auto &mesh = loaded.try_value()->mesh;
        for (const auto vertex : mesh.indices16())
        {
            const auto position = mesh.positions()[vertex];
            triangles.push_back({position.x, position.y, position.z});
        }
    }
    CHECK(triangles == std::vector<std::array<float, 3>>{{2, 3, 4}, {3, 3, 4}, {3, 4, 4},
                                                        {2, 3, 4}, {3, 4, 4}, {2, 4, 4}});
    const auto originalFirstPart = files.read_all(partPaths[0]);
    CHECK(originalFirstPart.has_value());
    const auto altered = std::string(contents).replace(contents.find("v 2 3 4"), 7, "v 9 3 4");
    CHECK(write_text(files, root, "Hall.obj", altered));
    const auto refused = cue::import_model_scene(failing, root, *source.try_value(), generate, budget);
    CHECK(!refused.has_value() && refused.try_error()->operation == "Probe.part_publish");
    const auto restoredFirstPart = files.read_all(partPaths[0]);
    CHECK(restoredFirstPart.has_value() && *restoredFirstPart.try_value() == *originalFirstPart.try_value());

    const auto usedIds = next;
    constexpr std::array editedColor{0.1f, 0.2f, 0.3f, 1.f};
    CHECK(cue::set_material_base_color(files, root, material.source, editedColor).has_value());
    const auto reimported = cue::import_model_scene(files, root, *source.try_value(), generate, budget);
    CHECK(reimported.has_value() && reimported.try_value()->parts.size() == parts.size() && next == usedIds);
    CHECK(reimported.try_value()->parts[0].meshId == parts[0].meshId &&
          reimported.try_value()->parts[1].meshId == parts[1].meshId);
    const auto updated = cue::AssetCatalog::load(files, root);
    CHECK(updated.has_value() && updated.try_value()->materials().front().baseColor == editedColor);
    return 0;
}

struct FbxNodeFixture final
{
    std::string_view name;
    unsigned translationX;
    unsigned endX;
};

/// @brief 共有 Part の書込み後、Node の対応表の置換だけを失敗させる
struct FailingNodeLayoutFile final : cue::tests::FileSystemProbe
{
    using FileSystemProbe::FileSystemProbe;

    /// @brief 対応表まで進んだときの Part 公開数を記録し、復元は実 FileSystem に委ねる
    cue::Result<cue::FileSaveOutcome> replace_file(const cue::Path &a_path,
                                                    std::span<const std::byte> a_data) override
    {
        if (a_path.extension() == ".cuenodes")
        {
            modelsBeforeFailure = modelWrites;
            return cue::Result<cue::FileSaveOutcome>::failure(
                {cue::ErrorCategory::PlatformFailure, "Probe.node_layout_publish"});
        }
        if (a_path.extension() == ".cuemodel")
        {
            ++modelWrites;
        }
        return FileSystemProbe::replace_file(a_path, a_data);
    }

    std::size_t modelWrites = 0;
    std::size_t modelsBeforeFailure = 0;
};

/// @brief FBX の並び順と ID を変更できる、局所座標の三角形と親 Node を作る
std::string make_editable_fbx(std::span<const FbxNodeFixture> a_nodes)
{
    std::string text = R"fbx(; FBX 7.4.0 project file
FBXHeaderExtension: {
    FBXHeaderVersion: 1003
    FBXVersion: 7400
}
GlobalSettings: {
    Version: 1000
    Properties70: {
        P: "UpAxis", "int", "Integer", "", 1
        P: "UpAxisSign", "int", "Integer", "", 1
        P: "FrontAxis", "int", "Integer", "", 2
        P: "FrontAxisSign", "int", "Integer", "", 1
        P: "CoordAxis", "int", "Integer", "", 0
        P: "CoordAxisSign", "int", "Integer", "", 1
        P: "UnitScaleFactor", "double", "Number", "", 100
    }
}
Objects: {
    Model: 101, "Model::Room", "Null" {
        Version: 232
        Properties70: {
            P: "Lcl Translation", "Lcl Translation", "", "A", 100,0,0
        }
    }
    Material: 201, "Material::Surface", "" {
        Version: 102
        ShadingModel: "lambert"
        MultiLayer: 0
        Properties70: {
            P: "DiffuseColor", "Color", "", "A", 1,1,1
        }
    }
)fbx";
    std::string connections = "}\nConnections: {\n    C: \"OO\",101,0\n";
    for (std::size_t index = 0; index < a_nodes.size(); ++index)
    {
        const auto &node = a_nodes[index];
        const auto geometryId = std::to_string(300 + index);
        const auto nodeId = std::to_string(400 + index);
        text += "    Geometry: " + geometryId + ", \"Geometry::Triangle\", \"Mesh\" {\n"
                "        Vertices: *9 { a: 0,0,0," + std::to_string(node.endX) + ",0,0,0,1,0 }\n"
                "        PolygonVertexIndex: *3 { a: 0,1,-3 }\n"
                "    }\n";
        text += "    Model: " + nodeId + ", \"Model::" + std::string(node.name) + "\", \"Mesh\" {\n";
        text += "        Version: 232\n"
                "        Properties70: {\n"
                "            P: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\", " +
                std::to_string(node.translationX) + ",0,0\n"
                "        }\n"
                "    }\n";
        connections += "    C: \"OO\"," + nodeId + ",101\n";
        connections += "    C: \"OO\"," + geometryId + ',' + nodeId + '\n';
        connections += "    C: \"OO\",201," + nodeId + '\n';
    }
    return text + connections + "}\n";
}

/// @brief FBX の Node 順と頂点が変わっても既存 Scene が借りる Asset と Mesh 番号を保つ
int test_editable_fbx_reimport()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto &root = fixture.root;
    const auto source = root.join("Room.fbx");
    CHECK(source.has_value());
    std::size_t next = 0;
    const auto generate = [&]() -> cue::Result<std::string>
    {
        return cue::Result<std::string>::success(
            "e7d73027-0000-4000-8000-" + std::to_string(100000000000ull + ++next));
    };
    cue::ModelSceneImportBudget budget;
    budget.maxPartVertices = 6;
    budget.maxPartIndices = 6;
    const auto import = [&](cue::IFileSystem &a_files, std::span<const FbxNodeFixture> a_nodes)
    {
        if (!write_text(files, root, "Room.fbx", make_editable_fbx(a_nodes)))
        {
            return cue::Result<cue::ImportedModelScene>::failure({cue::ErrorCategory::PlatformFailure, "test.write"});
        }
        return cue::import_model_scene(a_files, root, *source.try_value(), generate, budget,
                                       cue::FbxAnimationImport::Reject, true);
    };
    constexpr std::array k_original{FbxNodeFixture{"Door", 5, 1}, FbxNodeFixture{"Window", 9, 1},
                                    FbxNodeFixture{"Roof", 12, 1}};
    const auto baseline = import(files, k_original);
    if (const auto *error = baseline.try_error())
    {
        std::fprintf(stderr, "Editable FBX first import: %s\n", error->operation.c_str());
    }
    CHECK(baseline.has_value() && baseline.try_value()->parts.size() == 2 && baseline.try_value()->nodes.size() == 4);
    CHECK(baseline.try_value()->nodes.front().name == "Room" && !baseline.try_value()->nodes.front().parentIndex &&
          baseline.try_value()->nodes.front().localTransform.position.x == 100.0f);
    const auto originalCatalog = cue::AssetCatalog::load(files, root);
    CHECK(originalCatalog.has_value());
    const auto &oldNodes = baseline.try_value()->nodes;
    const auto oldDoor = std::ranges::find(oldNodes, "Door", &cue::ImportedSceneNode::name);
    CHECK(oldDoor != oldNodes.end() && oldDoor->meshes.size() == 1 && oldDoor->localTransform.position.x == 5.0f);
    const auto oldDoorAsset = originalCatalog.try_value()->model(oldDoor->meshes.front().meshId);
    CHECK(oldDoorAsset.has_value());
    const std::vector<cue::ModelLodLevel> lodLevels{{12.0f, 0.5f}, {30.0f, 0.125f}};
    CHECK(cue::set_model_lod_levels(files, root, (*oldDoorAsset.try_value())->source, lodLevels).has_value());
    const auto oldModel = cue::read_model_asset(files, (*oldDoorAsset.try_value())->source);
    CHECK(oldModel.has_value() && oldDoor->meshes.front().modelMeshIndex < oldModel.try_value()->asset.meshes.size());
    const auto &oldDoorRange = oldModel.try_value()->asset.meshes[oldDoor->meshes.front().modelMeshIndex];
    const auto oldPositions = oldModel.try_value()->mesh.positions().subspan(oldDoorRange.firstVertex,
                                                                            oldDoorRange.vertexCount);
    const auto xCoordinate = [](const auto &a_vertex) { return a_vertex.x; };
    CHECK(std::ranges::max(oldPositions | std::views::transform(xCoordinate)) == 1.0f);

    // 元 Node ID と Sibling 順は変わるが、同じ Room/Door が同じ Mesh を参照する
    constexpr std::array k_changed{FbxNodeFixture{"Roof", 12, 1}, FbxNodeFixture{"Window", 9, 1},
                                   FbxNodeFixture{"Door", 7, 2}};
    const auto updated = import(files, k_changed);
    if (const auto *error = updated.try_error())
    {
        std::fprintf(stderr, "Editable FBX reimport: %s\n", error->operation.c_str());
    }
    CHECK(updated.has_value() && updated.try_value()->parts.size() == 2 && updated.try_value()->nodes.size() == 4);
    const auto updatedCatalog = cue::AssetCatalog::load(files, root);
    CHECK(updatedCatalog.has_value() && updatedCatalog.try_value()->models().size() == 2);
    for (const auto &fixtureNode : k_original)
    {
        const auto &newNodes = updated.try_value()->nodes;
        const auto oldNode = std::ranges::find(oldNodes, fixtureNode.name, &cue::ImportedSceneNode::name);
        const auto newNode = std::ranges::find(newNodes, fixtureNode.name, &cue::ImportedSceneNode::name);
        CHECK(oldNode != oldNodes.end() && newNode != newNodes.end() && oldNode->parentIndex && newNode->parentIndex);
        CHECK(oldNodes[*oldNode->parentIndex].name == "Room" && newNodes[*newNode->parentIndex].name == "Room" &&
              oldNode->meshes.size() == 1 && newNode->meshes.size() == 1);
        const auto &originalMesh = oldNode->meshes.front();
        const auto &updatedMesh = newNode->meshes.front();
        CHECK(originalMesh.meshId == updatedMesh.meshId && originalMesh.modelMeshIndex == updatedMesh.modelMeshIndex);
        const auto asset = updatedCatalog.try_value()->model(updatedMesh.meshId);
        CHECK(asset.has_value());
        const auto model = cue::read_model_asset(files, (*asset.try_value())->source);
        CHECK(model.has_value() && updatedMesh.modelMeshIndex < model.try_value()->asset.meshes.size());
        const bool usesSameModel = originalMesh.meshId == oldDoor->meshes.front().meshId;
        CHECK(usesSameModel ? model.try_value()->asset.lodLevels == lodLevels : model.try_value()->asset.lodLevels.empty());
        const auto &range = model.try_value()->asset.meshes[updatedMesh.modelMeshIndex];
        const auto positions = model.try_value()->mesh.positions().subspan(range.firstVertex, range.vertexCount);
        CHECK(std::ranges::max(positions | std::views::transform(xCoordinate)) ==
              (fixtureNode.name == "Door" ? 2.0f : 1.0f));
        CHECK(newNode->localTransform.position.x ==
              (fixtureNode.name == "Door" ? 7.0f : static_cast<float>(fixtureNode.translationX)));
        const auto local = newNode->localTransform.to_matrix();
        const auto room = newNodes[*newNode->parentIndex].localTransform.to_matrix();
        CHECK(local.has_value() && room.has_value());
        const auto worldOrigin = cue::math::transform_point(cue::math::float3{},
                                                            *local.try_value() * *room.try_value());
        CHECK(worldOrigin.has_value() && worldOrigin.try_value()->x == 100.0f + newNode->localTransform.position.x);
    }

    // 消えた Node や同名の Sibling で照合できない場合も、既存の公開データを保護する
    const auto outputs = files.list_directory(root);
    CHECK(outputs.has_value());
    std::vector<std::pair<cue::Path, std::vector<std::byte>>> backup;
    for (const auto &path : *outputs.try_value())
    {
        if (path.utf8() == source.try_value()->utf8())
        {
            continue;
        }
        auto data = files.read_all(path);
        CHECK(data.has_value());
        backup.emplace_back(path, data.take_value());
    }
    const auto ambiguous = std::array{k_changed[0], FbxNodeFixture{"Door", 9, 1}, k_changed[2]};
    const auto missing = import(files, std::span{k_changed}.first(2));
    CHECK(!missing.has_value() && missing.try_error()->operation.starts_with("SceneImporter.source_node_missing:"));
    const auto duplicate = import(files, ambiguous);
    CHECK(!duplicate.has_value() && duplicate.try_error()->operation == "SceneImporter.ambiguous_node:Door");
    FailingNodeLayoutFile failing(files);
    const auto refused = import(failing, k_original);
    CHECK(!refused.has_value() && refused.try_error()->operation == "Probe.node_layout_publish" &&
          failing.modelsBeforeFailure == 2);
    const auto remaining = files.list_directory(root);
    CHECK(remaining.has_value() && remaining.try_value()->size() == outputs.try_value()->size());
    for (const auto &[path, original] : backup)
    {
        const auto kept = files.read_all(path);
        CHECK(kept.has_value() && *kept.try_value() == original);
    }
    return 0;
}
} // namespace

/// @brief OBJ の UV 境界と依存参照を検証し、再 Import と不正な依存の拒否を確認する
int main()
{
    if (const int result = test_multiple_materials(); result != 0)
    {
        return result;
    }
    if (const int result = test_model_scene(); result != 0)
    {
        return result;
    }
    if (const int result = test_editable_fbx_reimport(); result != 0)
    {
        return result;
    }
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    auto root = fixture.root.join("Content");
    CHECK(root.has_value());
    const auto &content = *root.try_value();
    constexpr auto k_vertices = "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\n";
    const std::string obj = std::string("mtllib Mats/Model.mtl\n") + k_vertices +
                            "vt 0.25 0.25\nvt 0.75 0.25\nvt 0.75 0.75\nvt 0 0\nvt 0.25 0.75\n"
                            "usemtl Surface\nf 1/1 2/2 3/3\nf 1/4 3/3 4/5\n";
    constexpr auto k_mtl = "newmtl Surface\nKd 0.5 0.25 1\nmap_Kd ../../Textures/UV.png\n";
    CHECK(write_text(files, content, "Models/Model.obj", obj));
    CHECK(write_text(files, content, "Models/Mats/Model.mtl", k_mtl));
    // Importer は元画像の場所と ID を解決する。画素の展開は描画側が担当する
    CHECK(write_text(files, content, "Textures/UV.png", "Texture bytes fixture"));
    auto objPath = content.join("Models/Model.obj");
    CHECK(objPath.has_value());

    constexpr std::array<std::string_view, 3> ids = {"67dc366c-de02-4f19-820e-e929fba54a0f",
                                                     "d35cc395-7476-480e-9f8b-914fecebf70f",
                                                     "7248a69e-ced0-4d74-9195-ee0ded44ec95"};
    std::size_t nextId = 0;
    const auto generate = [&]() -> cue::Result<std::string>
    {
        if (nextId >= ids.size())
            return cue::Result<std::string>::failure({cue::ErrorCategory::InvalidState, "test.id_exhausted"});
        return cue::Result<std::string>::success(std::string(ids[nextId++]));
    };
    auto imported = cue::import_obj_model(files, content, *objPath.try_value(), generate);
    if (!imported.has_value())
        std::fprintf(stderr, "%s\n", imported.try_error()->operation.c_str());
    CHECK(imported.has_value() && imported.try_value()->meshId == ids[0] && imported.try_value()->materialId == ids[1]);
    auto catalog = cue::AssetCatalog::load(files, content);
    CHECK(catalog.has_value() && catalog.try_value()->models().size() == 1 &&
          catalog.try_value()->textures().size() == 1);
    const auto &registered = catalog.try_value()->models().front();
    auto loaded = cue::read_model_asset(files, registered.source);
    CHECK(loaded.has_value() && registered.materialSlots.size() == 1 &&
          registered.materialSlots.front().materialAssetId == ids[1]);
    const auto &mesh = loaded.try_value()->mesh;
    CHECK(mesh.index_count() == 6 && mesh.positions().size() == 5 && mesh.normals().size() == mesh.uv0().size());
    CHECK(std::ranges::all_of(mesh.normals(), [](const auto &a_normal) { return a_normal.z == 1.0f; }));
    CHECK(std::ranges::any_of(mesh.uv0(), [](const auto &a_uv) { return a_uv.x == 0.25f && a_uv.y == 0.75f; }));
    CHECK(std::ranges::any_of(mesh.uv0(), [](const auto &a_uv) { return a_uv.x == 0.0f && a_uv.y == 1.0f; }));
    const auto &material = catalog.try_value()->materials().front();
    CHECK(material.baseColor[0] == 0.5f && material.baseColorTexture == ids[2]);
    auto editedMaterial = material;
    editedMaterial.baseColor[0] = 0.125f;
    CHECK(cue::set_material_base_color(files, content, material.source, editedMaterial.baseColor).has_value());
    const auto oldV1 = cue::encode_model_asset(ids[0], ids[1], mesh);
    CHECK(oldV1.has_value() && files.replace_file(registered.source, *oldV1.try_value()).has_value());
    CHECK(write_text(files, content, "Models/Mats/Model.mtl",
                     "newmtl Surface\nKd 1 0.25 0.5\nmap_Kd ../../Textures/UV.png\n"));
    std::string editedObj = obj;
    editedObj.replace(editedObj.find("v 1 0 0"), 7, "v 2 0 0");
    CHECK(write_text(files, content, "Models/Model.obj", editedObj));
    auto repeated = cue::import_obj_model(files, content, *objPath.try_value(), generate);
    CHECK(repeated.has_value() && repeated.try_value()->meshId == ids[0] && repeated.try_value()->materialId == ids[1]);
    auto kept = cue::AssetCatalog::load(files, content);
    CHECK(kept.has_value() && kept.try_value()->materials().front().baseColor == editedMaterial.baseColor &&
          kept.try_value()->materials().front().baseColorTexture == ids[2]);
    auto changed = cue::read_model_asset(files, registered.source);
    CHECK(changed.has_value() && std::ranges::any_of(changed.try_value()->mesh.positions(),
          [](const auto &a_position) { return a_position.x == 2.0f; }));
    CHECK(changed.try_value()->asset.materialSlots.front().id == "default" &&
          changed.try_value()->asset.materialSlots.front().name == "Surface");

    const auto originalModelFile = files.read_all(registered.source, 4096);
    CHECK(originalModelFile.has_value());
    CHECK(write_text(files, content, "Models/Mats/Model.mtl", "newmtl Surface\nmap_Kd Missing.png\n"));
    auto missing = cue::import_obj_model(files, content, *objPath.try_value(), generate);
    const auto modelAfterError = files.read_all(registered.source, 4096);
    const auto materialAfterError = cue::AssetCatalog::load(files, content);
    CHECK(!missing.has_value() && modelAfterError.has_value() &&
          *modelAfterError.try_value() == *originalModelFile.try_value() && materialAfterError.has_value() &&
          materialAfterError.try_value()->materials().front().baseColor == editedMaterial.baseColor);
    // MTL の画像指定を外しても、保持する Material が画像を使う場合は UV を要求する
    CHECK(write_text(files, content, "Models/Mats/Model.mtl", "newmtl Surface\nKd 1 0.25 0.5\n"));
    CHECK(write_text(files, content, "Models/Model.obj",
                     std::string("mtllib Mats/Model.mtl\n") + k_vertices + "usemtl Surface\nf 1 2 3\n"));
    auto withoutUv = cue::import_obj_model(files, content, *objPath.try_value(), generate);
    CHECK(!withoutUv.has_value() &&
          withoutUv.try_error()->operation.starts_with("ObjImporter.retained_material_requires_uv:"));
    CHECK(write_text(files, content, "Models/Model.obj", editedObj));
    CHECK(write_text(files, content, "Models/Mats/Model.mtl",
                     "newmtl Surface\nKd 1 0.25 0.5\nmap_Kd ../../Textures/UV.png\n"));
    auto refreshed = cue::import_obj_model(files, content, *objPath.try_value(), generate,
                                           cue::ObjMaterialImport::FromSource);
    CHECK(refreshed.has_value() && refreshed.try_value()->meshId == ids[0] &&
          refreshed.try_value()->materialId == ids[1]);
    auto updated = cue::AssetCatalog::load(files, content);
    CHECK(updated.has_value() && updated.try_value()->materials().front().baseColor[0] == 1.0f &&
          updated.try_value()->materials().front().baseColorTexture == ids[2]);

    // Content の外への参照や拡張子違いでモデルを生成しない
    CHECK(write_text(files, fixture.root, "Outside.mtl", k_mtl));
    CHECK(write_text(files, content, "Models/Outside.obj",
                     std::string("mtllib ../../Outside.mtl\n") + k_vertices + "f 1 2 3\n"));
    CHECK(write_text(files, content, "Models/Model.fbx", obj));
    auto outsidePath = content.join("Models/Outside.obj");
    auto unsupportedPath = content.join("Models/Model.fbx");
    CHECK(outsidePath.has_value() && unsupportedPath.has_value());
    auto outside = cue::import_obj_model(files, content, *outsidePath.try_value(), generate);
    if (const auto *error = outside.try_error(); error && !error->operation.starts_with("ObjImporter.outside_content"))
    {
        std::fprintf(stderr, "%s\n", error->operation.c_str());
    }
    CHECK(!outside.has_value() && outside.try_error()->operation.starts_with("ObjImporter.outside_content"));
    auto unsupported = cue::import_obj_model(files, content, *unsupportedPath.try_value(), generate);
    CHECK(!unsupported.has_value() && unsupported.try_error()->operation == "ObjImporter.source_arguments");
    auto after = cue::AssetCatalog::load(files, content);
    CHECK(after.has_value() && after.try_value()->models().size() == 1);
    return 0;
}
