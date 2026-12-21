#include <WindowsHost/SessionAudio.h>

#include <Assets/ResourceManager.h>
#include <Audio/WindowsAudioSystem.h>
#include <Platform/Diagnostics.h>

namespace cue
{
std::unique_ptr<IAudioSystem> create_windows_session_audio(ResourceManager *a_resources)
{
    if (!a_resources)
    {
        return create_silent_audio_system();
    }
    const auto report = [](const Error &a_error) { report_log_error("Audio", a_error, LogLevel::Warning); };
    auto created = create_windows_audio_system([a_resources](std::string_view a_id, std::stop_token a_stop)
                                               { return a_resources->read_audio(a_id, a_stop); }, report);
    if (!created.has_value())
    {
        report(*created.try_error());
        return create_silent_audio_system();
    }
    return created.take_value();
}
} // namespace cue
