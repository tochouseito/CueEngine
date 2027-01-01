#include <Runtime/Components/ScriptComponent.h>

#include <new>
#include <utility>

#include <Runtime/World.h>

namespace cue
{
Result<void> ScriptComponent::attach(World &a_world, EntityHandle a_entity,
                                     const std::vector<ScriptDescriptor> &a_scripts)
{
    auto component = a_world.add_component<ScriptComponent>(a_entity);
    if (!component.has_value())
    {
        return Result<void>::failure(*component.try_error());
    }
    return (*component.try_value())->set_scripts(a_scripts);
}

Result<void> ScriptComponent::set_scripts(std::vector<ScriptDescriptor> a_scripts)
{
    if (a_scripts.size() > k_maxScriptsPerObject)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "ScriptComponent.limit"});
    }
    for (std::size_t index = 0; index < a_scripts.size(); ++index)
    {
        auto valid = validate_script(a_scripts[index]);
        if (!valid.has_value())
        {
            return valid;
        }
        for (std::size_t previous = 0; previous < index; ++previous)
        {
            if (a_scripts[previous].instanceId == a_scripts[index].instanceId)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "ScriptComponent.duplicate"});
            }
        }
    }
    if (a_scripts == scripts())
    {
        return Result<void>::success();
    }
    try
    {
        m_scripts = std::make_shared<const std::vector<ScriptDescriptor>>(std::move(a_scripts));
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "ScriptComponent.snapshot"});
    }
    return Result<void>::success();
}

const std::vector<ScriptDescriptor> &ScriptComponent::scripts() const noexcept
{
    static const std::vector<ScriptDescriptor> empty;
    return m_scripts ? *m_scripts : empty;
}
} // namespace cue
