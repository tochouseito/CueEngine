#pragma once

#include <algorithm>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <Foundation/Uuid.h>
#include <Platform/FileSystem.h>
#include <Scene/AnimationControllerFormat.h>
#include <Scene/Scene.h>

namespace cue::controller_files
{
using Library = std::vector<std::shared_ptr<const AnimationController>>;

/// @brief Scene が持つ確定版と分離して、別 Scene でも選択できる定義だけを集める
[[nodiscard]] inline Result<Library> load(IFileSystem &a_files, const Path &a_content)
{
    using R = Result<Library>;
    Library controllers;
    auto directory = a_content.join("Animation");
    if (!directory.has_value())
    {
        return R::failure(*directory.try_error());
    }
    auto info = a_files.stat(*directory.try_value());
    if (!info.has_value())
    {
        return R::failure(*info.try_error());
    }
    if (!*info.try_value())
    {
        return R::success({});
    }
    if ((*info.try_value())->type != FileType::Directory)
    {
        return R::failure({ErrorCategory::InvalidArgument, "AnimationController.directory"});
    }
    auto paths = a_files.list_directory(*directory.try_value());
    if (!paths.has_value())
    {
        return R::failure(*paths.try_error());
    }
    for (const auto &path : *paths.try_value())
    {
        if (path.extension() != ".cueanimcontroller")
        {
            continue;
        }
        auto file = a_files.stat(path);
        if (!file.has_value() || !*file.try_value() || (*file.try_value())->type != FileType::Regular)
        {
            return R::failure({ErrorCategory::InvalidArgument, "AnimationController.file:" + path.filename()});
        }
        auto bytes = a_files.read_all(path, k_maxAnimationControllerBytes);
        if (!bytes.has_value())
        {
            return R::failure(*bytes.try_error());
        }
        const auto &data = *bytes.try_value();
        auto parsed = parse_animation_controller({data.empty() ? "" : reinterpret_cast<const char *>(data.data()),
                                                  data.size()});
        if (!parsed.has_value() || path.filename() != parsed.try_value()->id + ".cueanimcontroller")
        {
            return R::failure({ErrorCategory::InvalidArgument, "AnimationController.definition:" + path.filename()});
        }
        controllers.push_back(std::make_shared<const AnimationController>(parsed.take_value()));
    }
    std::ranges::sort(controllers, [](const auto &a_left, const auto &a_right)
    {
        return a_left->id < a_right->id;
    });
    return R::success(std::move(controllers));
}

/// @brief 編集した定義だけを保存する。別シーンから既存のライブラリを開いた場合は上書きしない
[[nodiscard]] inline Result<void> save(IFileSystem &a_files, const Path &a_content, const SceneDescriptor &a_scene,
                                        std::span<const std::string> a_dirty, const Library &a_previous)
{
    using R = Result<void>;
    if (a_dirty.empty())
    {
        return R::success();
    }
    auto current = load(a_files, a_content);
    if (!current.has_value())
    {
        return R::failure(*current.try_error());
    }
    auto directory = a_content.join("Animation");
    if (!directory.has_value())
    {
        return R::failure(*directory.try_error());
    }
    auto created = a_files.create_directories(*directory.try_value());
    if (!created.has_value())
    {
        return created;
    }
    for (const auto &id : a_dirty)
    {
        const auto object = std::ranges::find_if(a_scene.objects, [&](const auto &a_obj)
        {
            return a_obj.mesh && a_obj.mesh->controller && a_obj.mesh->controller->id == id;
        });
        if (object == a_scene.objects.end())
        {
            continue;
        }
        const auto &definition = *object->mesh->controller;
        const auto find = [&](const Library &a_library) -> const AnimationController *
        {
            const auto it = std::ranges::find_if(a_library, [&](const auto &a_value) { return a_value->id == id; });
            return it == a_library.end() ? nullptr : it->get();
        };
        const auto *old = find(a_previous);
        const auto *disk = find(*current.try_value());
        if (disk && *disk == definition)
        {
            continue;
        }
        if (!is_valid_uuid_text(id) || (old == nullptr) != (disk == nullptr) || (old && *old != *disk))
        {
            return R::failure({ErrorCategory::InvalidState, "AnimationController.external_change:" + id});
        }
        auto text = serialize_animation_controller(definition);
        if (!text.has_value())
        {
            return R::failure(*text.try_error());
        }
        auto target = directory.try_value()->join(id + ".cueanimcontroller");
        if (!target.has_value())
        {
            return R::failure(*target.try_error());
        }
        auto written = a_files.replace_file(*target.try_value(), std::as_bytes(std::span{*text.try_value()}));
        if (!written.has_value())
        {
            return R::failure(*written.try_error());
        }
    }
    return R::success();
}
} // namespace cue::controller_files
