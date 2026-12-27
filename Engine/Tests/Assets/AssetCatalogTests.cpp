#include <Assets/AssetCatalog.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/AssetPack.h>
#include <Assets/AudioDecode.h>
#include <Assets/BuiltinMesh.h>
#include <Assets/TextureData.h>
#include <Memory/MemoryAllocator.h>
#include <Platform/AsyncFile.h>

#include "../Support/FileSystemProbe.h"
#include "../Support/TemporaryFiles.h"

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "AssetCatalog test failed at %d: %s\n", __LINE__, #__VA_ARGS__);                         \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

constexpr std::string_view k_textureId = "67dc366c-de02-4f19-820e-e929fba54a0f";
constexpr std::string_view k_materialId = "d35cc395-7476-480e-9f8b-914fecebf70f";
constexpr std::string_view k_otherId = "7248a69e-ced0-4d74-9195-ee0ded44ec95";
constexpr std::string_view k_modelId = "f149fddd-d27b-4fd4-9ebe-48a220f7ff40";
constexpr std::string_view k_sceneId = "ff8c2333-150b-4837-a102-0c8bb85b7d21";
constexpr std::string_view k_audioId = "684a12cd-963f-459b-a07d-6c578ed0f682";

/// @brief 長さが足りない完了と、待機中に Stop が入る完了を区別する
struct ReadState final
{
    std::span<const std::byte> content;
    std::stop_source *stop = nullptr;
    bool hasCancelled = false;
    bool hasWaited = false;
    unsigned openCount = 0;
    std::uint64_t offset = 1;
    std::size_t length = 0;
    const cue::MemoryAllocator *allocator = nullptr;
    const std::byte *destination = nullptr;
    std::size_t allocatedDuringCancel = 0;
};

/// @brief Pack が持つ Stop Token の通知が、保留 Request だけへ届くか検証する
class AsyncReadProbe final : public cue::IAsyncRead
{
  public:
    /// @brief 指定バイト数の領域を完了か取消まで所有する
    AsyncReadProbe(ReadState &a_state, cue::MemoryBuffer a_buffer) : m_state(a_state), m_buffer(std::move(a_buffer))
    {
    }

    /// @brief 試験用の Request は wait の開始まで保留する
    cue::Result<std::optional<cue::AsyncReadCompletion>> poll() override
    {
        return cue::Result<std::optional<cue::AsyncReadCompletion>>::success(std::nullopt);
    }

    /// @brief 待機中の Stop、短い完了、正常完了を試験条件に応じて返す
    cue::Result<cue::AsyncReadCompletion> wait() override
    {
        m_state.hasWaited = true;
        if (m_state.stop)
            static_cast<void>(m_state.stop->request_stop());
        if (m_state.hasCancelled)
        {
            m_buffer.reset();
            return cue::Result<cue::AsyncReadCompletion>::success({cue::AsyncReadStatus::Cancelled, 0, {}});
        }
        const auto size = m_state.content.empty() ? m_buffer.size() - 1 : m_buffer.size();
        return cue::Result<cue::AsyncReadCompletion>::success(
            {cue::AsyncReadStatus::Completed, size, std::move(m_buffer)});
    }

    /// @brief 取消通知時点では Buffer が OS に借用されている状態として扱う
    cue::Result<void> cancel() override
    {
        m_state.hasCancelled = true;
        m_state.allocatedDuringCancel = m_state.allocator->statistics().allocatedBytes;
        return cue::Result<void>::success();
    }

  private:
    ReadState &m_state;
    cue::MemoryBuffer m_buffer;
};

/// @brief Header の範囲指定と #157 の Allocator の利用を観測する
class AsyncFileProbe final : public cue::IAsyncFile
{
  public:
    /// @brief Probe を所有する Fixture の状態を借用する
    explicit AsyncFileProbe(ReadState &a_state) : m_state(a_state)
    {
    }

    /// @brief 短い完了だけを試す場合は、Header 分のサイズを返す
    cue::Result<std::uint64_t> size() const override
    {
        return cue::Result<std::uint64_t>::success(m_state.content.empty() ? 16 : m_state.content.size());
    }

    /// @brief 指定範囲の確保と Request の生成だけを行い、完了は wait に委ねる
    cue::Result<std::unique_ptr<cue::IAsyncRead>> read(std::uint64_t a_offset, std::size_t a_length,
                                                       const cue::MemoryAllocator &a_allocator) override
    {
        using readResult = cue::Result<std::unique_ptr<cue::IAsyncRead>>;
        m_state.offset = a_offset;
        m_state.length = a_length;
        if (m_state.content.empty() ? a_length != 16
                                    : (a_offset > m_state.content.size() ||
                                       a_length > m_state.content.size() - a_offset))
        {
            return readResult::failure({cue::ErrorCategory::InvalidArgument, "AsyncFileProbe.length"});
        }
        m_state.allocator = &a_allocator;
        auto data = a_allocator.allocate(a_length);
        if (!data.has_value())
            return readResult::failure(*data.try_error());
        auto destination = data.try_value()->bytes();
        m_state.destination = destination.data();
        if (m_state.content.empty())
        {
            std::ranges::fill(destination, std::byte{0});
        }
        else
        {
            std::ranges::copy(m_state.content.subspan(static_cast<std::size_t>(a_offset), a_length), destination.begin());
        }
        return readResult::success(std::make_unique<AsyncReadProbe>(m_state, data.take_value()));
    }

  private:
    ReadState &m_state;
};

/// @brief 同期 Open を禁止し、Pack が位置指定 I/O だけで開かれることを観測する
class AsyncPackFiles final : public cue::tests::FileSystemProbe
{
  public:
    /// @brief 他の操作には既存の FileSystem Probe を利用する
    AsyncPackFiles(cue::IFileSystem &a_files, ReadState &a_state) : FileSystemProbe(a_files), m_state(a_state)
    {
        failRead = true;
    }

    /// @brief 非同期 Open を記録し、仮想 Handle を返す
    cue::Result<std::unique_ptr<cue::IAsyncFile>> open_async(const cue::Path &) override
    {
        ++m_state.openCount;
        return cue::Result<std::unique_ptr<cue::IAsyncFile>>::success(std::make_unique<AsyncFileProbe>(m_state));
    }

  private:
    ReadState &m_state;
};

/// @brief 途中 EOF、確保上限、投入前と保留中の取消後に Pack や Buffer が残らないことを検証する
int test_async_read_failures()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    ReadState state;
    AsyncPackFiles files(*fixture.files, state);
    auto path = fixture.root.join("Transient.cuepak");
    auto created = cue::MemoryAllocator::create({16});
    CHECK(path.has_value() && created.has_value());
    auto allocator = created.take_value();

    const auto shortRead = cue::AssetPack::open_async(files, *path.try_value(), *allocator);
    CHECK(!shortRead.has_value() && shortRead.try_error()->operation == "AssetPack.truncated");
    CHECK(state.hasWaited && state.offset == 0 && state.length == 16 && !state.hasCancelled);
    CHECK(allocator->statistics().allocatedBytes == 0);

    auto constrained = cue::MemoryAllocator::create({15});
    CHECK(constrained.has_value());
    state = {};
    const auto exhausted = cue::AssetPack::open_async(files, *path.try_value(), **constrained.try_value());
    CHECK(!exhausted.has_value() && state.openCount == 1 && state.length == 16 && !state.hasWaited);
    CHECK((*constrained.try_value())->statistics().allocatedBytes == 0);

    std::stop_source stop;
    state = {.stop = &stop};
    const auto cancelled = cue::AssetPack::open_async(files, *path.try_value(), *allocator, stop.get_token());
    CHECK(!cancelled.has_value() && cancelled.try_error()->operation == "AssetPack.cancelled");
    CHECK(state.openCount == 1 && state.hasWaited && state.hasCancelled && state.allocatedDuringCancel == 16);
    CHECK(allocator->statistics().allocatedBytes == 0);

    const auto alreadyStopped = cue::AssetPack::open_async(files, *path.try_value(), *allocator, stop.get_token());
    CHECK(!alreadyStopped.has_value() && alreadyStopped.try_error()->operation == "AssetPack.cancelled");
    CHECK(state.openCount == 1);
    return 0;
}

/// @brief 索引検証用のファイルを一時 Content だけに作成する
bool write(cue::IFileSystem &a_files, const cue::Path &a_root, std::string_view a_name, std::string_view a_content)
{
    auto path = a_root.join(a_name);
    return path.has_value() && a_files.write_all(*path.try_value(), std::as_bytes(std::span(a_content)), true).has_value();
}

/// @brief 検証対象以外を固定し、Material の参照先だけを切り換える
std::string material(std::string_view a_textureId)
{
    return "version=1\nassetId=" + std::string(k_materialId) +
           "\ntype=Material\nbaseColor=0.5,0.25,1,1\nbaseColorTexture=" + std::string(a_textureId) + '\n';
}

/// @brief 製品索引の Little Endian 整数を Fixture へ書き込む
void append(std::vector<std::byte> &a_bytes, std::uint64_t a_value, std::size_t a_width)
{
    for (std::size_t index = 0; index < a_width; ++index)
        a_bytes.push_back(static_cast<std::byte>((a_value >> (index * 8)) & 0xffu));
}

/// @brief Magic・永続 ID・Material 本文をパックに終端文字なしで連結する
void append(std::vector<std::byte> &a_bytes, std::string_view a_text)
{
    const auto bytes = std::as_bytes(std::span(a_text));
    a_bytes.insert(a_bytes.end(), bytes.begin(), bytes.end());
}

/// @brief Source と Pack の位置指定読込みが参照元の境界を保ち、取消で音源全体を確保しない
int test_audio_clips()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    const auto source = fixture.root.join("通知.WAV");
    const auto path = fixture.root.join("Audio.cuepak");
    const auto id = cue::AssetId::parse(k_audioId, cue::AssetKind::Audio);
    CHECK(source.has_value() && path.has_value() && id.has_value());

    std::vector<std::byte> wav;
    append(wav, "RIFF");
    append(wav, 40, 4);
    append(wav, "WAVEfmt ");
    append(wav, 16, 4);
    append(wav, 1, 2);
    append(wav, 1, 2);
    append(wav, 8000, 4);
    append(wav, 16000, 4);
    append(wav, 2, 2);
    append(wav, 16, 2);
    append(wav, "data");
    append(wav, 4, 4);
    append(wav, 0x44332211, 4);
    // 取込時に失敗させ、再生時まで非対応 WAV のエラーを先送りしない
    {
        auto oversized = wav;
        oversized.resize(cue::k_maxWaveBytes + 4);
        CHECK(files.write_all(*source.try_value(), oversized, true).has_value());
        const auto rejected = cue::import_audio(files, fixture.root, *source.try_value(), k_audioId, 0, 2);
        CHECK(!rejected.has_value() && rejected.try_error()->operation.starts_with("Audio.wave.over_16_MiB"));
    }
    CHECK(files.write_all(*source.try_value(), wav, true).has_value());
    // PCM は 2 Frame。空の区間を新規登録してから編集で回復する必要がないことを確認する
    const auto emptyLoop = cue::import_audio(files, fixture.root, *source.try_value(), k_audioId, 2, 0);
    CHECK(!emptyLoop.has_value() && emptyLoop.try_error()->operation.starts_with("Audio.clip.loop_range") &&
          emptyLoop.try_error()->operation.find("start=2 end=0 frames=2") != std::string::npos);
    auto imported = cue::import_audio(files, fixture.root, *source.try_value(), k_audioId, 0, 2);
    CHECK(imported.has_value());
    const auto count = cue::audio_frame_count(files, *imported.try_value());
    CHECK(count.has_value() && *count.try_value() == 2);
    const auto updated = cue::set_audio_loop(files, *imported.try_value(), 1, 0);
    CHECK(updated.has_value());
    CHECK(!cue::set_audio_loop(files, *updated.try_value(), 2, 0).has_value());
    CHECK(!cue::set_audio_loop(files, *updated.try_value(), 1, 3).has_value());
    CHECK(!cue::set_audio_loop(files, *updated.try_value(), 1, 1).has_value());
    CHECK(cue::validate_audio_definition(files, updated.try_value()->definition).has_value());
    const auto catalog = cue::AssetCatalog::load(files, fixture.root);
    CHECK(catalog.has_value() && catalog.try_value()->audio_clips().size() == 1);
    CHECK(catalog.try_value()->lookup(*id.try_value()).has_value());
    const auto wrongType = catalog.try_value()->model(k_audioId);
    CHECK(!wrongType.has_value() && wrongType.try_error()->operation == "AssetCatalog.type_mismatch");
    const auto loose = catalog.try_value()->read_audio(files, k_audioId);
    CHECK(loose.has_value() && loose.try_value()->encoding == cue::AudioEncoding::WavPcm &&
          loose.try_value()->size == wav.size() && loose.try_value()->loopStartFrame == 1 &&
          loose.try_value()->loopEndFrame == 0);
    const auto decoded = cue::audio::decode_wave(*loose.try_value(), {});
    CHECK(decoded.has_value() && decoded.try_value()->loop.begin == 1 && decoded.try_value()->loop.end == 2);
    auto invalid = *loose.try_value();
    invalid.loopStartFrame = 2;
    CHECK(!cue::audio::decode_wave(invalid, {}).has_value());
    invalid.loopStartFrame = 0;
    invalid.loopEndFrame = 3;
    CHECK(!cue::audio::decode_wave(invalid, {}).has_value());
    const auto pcm = loose.try_value()->read(44, 4, {});
    CHECK(pcm.has_value() && std::ranges::equal(*pcm.try_value(), std::span(wav).last(4)));
    CHECK(!loose.try_value()->read(44, 5, {}).has_value());

    // Audio Node の参照は音源の ID に限る。型違いの編集で直前の設定を失わない
    const auto fxPath = fixture.root.join("Chime.cuefx");
    CHECK(fxPath.has_value());
    auto chime = cue::create_effect_asset(files, fixture.root, *fxPath.try_value(), k_otherId);
    CHECK(chime.has_value());
    auto &speaker = chime.try_value()->emitters.front().node;
    speaker.id = 1;
    speaker.kind = cue::EffectNodeKind::Audio;
    speaker.assetId = k_audioId;
    CHECK(cue::save_effect_asset(files, fixture.root, *chime.try_value()).has_value());
    speaker.assetId = k_otherId;
    CHECK(!cue::save_effect_asset(files, fixture.root, *chime.try_value()).has_value());
    const auto storedAudio = cue::AssetCatalog::load(files, fixture.root);
    CHECK(storedAudio.has_value() &&
          storedAudio.try_value()->effects().front().emitters.front().node.assetId == k_audioId);

    constexpr std::size_t payloadOffset = 16 + 72;
    constexpr std::size_t audioHeaderSize = 24;
    constexpr std::size_t mediaSize = 4096;
    std::vector<std::byte> packed;
    append(packed, "CUEPACK6");
    append(packed, 1, 4);
    append(packed, 0, 4);
    append(packed, k_audioId);
    append(packed, 8, 4);
    append(packed, payloadOffset, 8);
    append(packed, audioHeaderSize + mediaSize, 8);
    append(packed, 1, 4);
    append(packed, 0, 4);
    append(packed, 0, 4);
    append(packed, 0, 4);
    append(packed, 2, 4);
    append(packed, 0, 4);
    append(packed, 10, 8);
    append(packed, 80, 8);
    append(packed, "OggS");
    packed.resize(payloadOffset + audioHeaderSize + mediaSize);
    const auto allocator = cue::MemoryAllocator::create({.byteLimit = 256});
    CHECK(allocator.has_value());
    ReadState state{.content = packed};
    AsyncPackFiles async(files, state);
    const auto opened = cue::AssetPack::open_index_async(async, *path.try_value(), **allocator.try_value());
    CHECK(opened.has_value());
    const auto clip = opened.try_value()->read_audio(*id.try_value());
    CHECK(clip.has_value() && clip.try_value()->encoding == cue::AudioEncoding::OggVorbis &&
          clip.try_value()->size == mediaSize && clip.try_value()->loopStartFrame == 10 &&
          clip.try_value()->loopEndFrame == 80);
    CHECK(state.offset == payloadOffset && state.length == audioHeaderSize);
    const auto header = clip.try_value()->read(0, 4, {});
    CHECK(header.has_value() && std::ranges::equal(*header.try_value(), std::as_bytes(std::span("OggS", 4))));
    CHECK(state.offset == payloadOffset + audioHeaderSize && state.length == 4);
    CHECK(!clip.try_value()->read(mediaSize - 1, 2, {}).has_value());
    CHECK(state.length == 4);

    std::stop_source stop;
    state.stop = &stop;
    const auto cancelled = clip.try_value()->read(100, 24, stop.get_token());
    CHECK(!cancelled.has_value() && state.hasCancelled && state.allocatedDuringCancel == 24);
    CHECK((*allocator.try_value())->statistics().allocatedBytes == 0);
    return 0;
}

/// @brief Scene の予算、I/O 取消中の所有、完了後のコピーなし移譲を確認する
int test_scene_buffers()
{
    using cue::AssetPack;
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    const auto path = fixture.root.join("SceneBuffer.cuepak");
    const auto id = cue::AssetId::parse(k_sceneId, cue::AssetKind::Scene);
    CHECK(path.has_value() && id.has_value());
    const auto text = "formatVersion=3\nsceneId=" + std::string(k_sceneId) + "\nname=Buffer\n";
    const auto expected = std::as_bytes(std::span(text));
    std::vector<std::byte> packed;
    append(packed, "CUEPACK3");
    append(packed, 1, 4);
    append(packed, 0, 4);
    append(packed, k_sceneId);
    append(packed, 4, 4);
    append(packed, 16 + 72, 8);
    append(packed, text.size(), 8);
    append(packed, 1, 4);
    append(packed, 0, 4);
    append(packed, 0, 4);
    append(packed, 0, 4);
    append(packed, text);
    CHECK(fixture.files->write_all(*path.try_value(), packed, true).has_value());

    cue::MemoryBuffer retained;
    {
        const auto owned = AssetPack::open(*fixture.files, *path.try_value());
        CHECK(owned.has_value());
        auto loaded = owned.try_value()->read_scene_buffer(*id.try_value());
        CHECK(loaded.has_value());
        retained = loaded.take_value();
    }
    // 既定の同期 Pack と、その Pack が所有する Allocator を破棄した後にも、本文は生存する
    CHECK(std::ranges::equal(retained.bytes(), expected));
    retained.reset();

    auto created = cue::MemoryAllocator::create({.byteLimit = packed.size()});
    CHECK(created.has_value());
    auto allocator = created.take_value();
    const auto sync = AssetPack::open(*fixture.files, *path.try_value(), *allocator);
    ReadState state{.content = packed};
    AsyncPackFiles files(*fixture.files, state);
    const auto async = AssetPack::open_index_async(files, *path.try_value(), *allocator);
    CHECK(sync.has_value() && async.has_value() && allocator->statistics().allocatedBytes == 0);

    auto occupied = allocator->allocate(packed.size());
    CHECK(occupied.has_value());
    state.hasWaited = false;
    for (const auto *pack : {sync.try_value(), async.try_value()})
    {
        const auto denied = pack->read_scene_buffer(*id.try_value());
        CHECK(!denied.has_value() && denied.try_error()->operation == "MemoryAllocator.capacity");
        CHECK(allocator->statistics().allocatedBytes == packed.size());
    }
    CHECK(!state.hasWaited);
    occupied.try_value()->reset();

    std::stop_source stop;
    state.stop = &stop;
    const auto cancelled = async.try_value()->read_scene_buffer(*id.try_value(), stop.get_token());
    CHECK(!cancelled.has_value() && cancelled.try_error()->operation == "AssetPack.cancelled");
    CHECK(state.hasWaited && state.hasCancelled && state.allocatedDuringCancel == expected.size());
    CHECK(allocator->statistics().allocatedBytes == 0);
    state.stop = nullptr;
    state.hasCancelled = false;

    for (const auto *pack : {sync.try_value(), async.try_value()})
    {
        auto read = pack->read_scene_buffer(*id.try_value());
        CHECK(read.has_value() && std::ranges::equal(read.try_value()->bytes(), expected));
        CHECK(allocator->statistics().allocatedBytes == expected.size());
        if (pack == async.try_value())
        {
            CHECK(read.try_value()->bytes().data() == state.destination);
        }
        read.try_value()->reset();
        CHECK(allocator->statistics().allocatedBytes == 0);
    }
    return 0;
}

/// @brief Pack の DDS 本文をコピーせず保持し、複製と Pack・Allocator 破棄後も Mip を借用できることを確認する
int test_texture_buffers()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    const auto path = fixture.root.join("TextureBuffer.cuepak");
    CHECK(path.has_value());

    std::vector<std::byte> dds(cue::k_ddsHeaderSize + 16);
    std::ranges::copy(std::as_bytes(std::span("DDS ", 4)), dds.begin());
    const auto write_u32 = [&](std::size_t a_offset, std::uint32_t a_value)
    {
        for (std::uint32_t index = 0; index < 4; ++index)
            dds[a_offset + index] = static_cast<std::byte>((a_value >> (index * 8)) & 0xffu);
    };
    write_u32(4, 124);
    write_u32(12, 2);
    write_u32(16, 2);
    write_u32(20, 8);
    write_u32(76, 32);
    write_u32(80, 4);
    std::ranges::copy(std::as_bytes(std::span("DX10", 4)), dds.begin() + 84);
    write_u32(128, 29);
    write_u32(132, 3);
    write_u32(140, 1);
    for (std::size_t index = cue::k_ddsHeaderSize; index < dds.size(); ++index)
        dds[index] = static_cast<std::byte>(index - cue::k_ddsHeaderSize);

    std::vector<std::byte> packed;
    append(packed, "CUEPACK3");
    append(packed, 1, 4);
    append(packed, 0, 4);
    append(packed, k_textureId);
    append(packed, 1, 4);
    append(packed, 16 + 72, 8);
    append(packed, dds.size(), 8);
    append(packed, 1, 4);
    append(packed, 0, 4);
    append(packed, 0, 4);
    append(packed, 0, 4);
    packed.insert(packed.end(), dds.begin(), dds.end());
    CHECK(fixture.files->write_all(*path.try_value(), packed, true).has_value());

    cue::TextureData retained;
    {
        auto created = cue::MemoryAllocator::create({.byteLimit = dds.size()});
        CHECK(created.has_value());
        auto allocator = created.take_value();
        ReadState state{.content = packed};
        AsyncPackFiles files(*fixture.files, state);
        auto pack = cue::AssetPack::open_index_async(files, *path.try_value(), *allocator);
        CHECK(pack.has_value() && allocator->statistics().allocatedBytes == 0);

        // DDS の I/O が保留中に Stop が入っても、完了確認まで領域を返さない
        std::stop_source duringRead;
        state.stop = &duringRead;
        const auto interrupted = pack.try_value()->read_texture(k_textureId, duringRead.get_token());
        CHECK(!interrupted.has_value() && interrupted.try_error()->operation == "AssetPack.cancelled" &&
              state.hasWaited && state.hasCancelled && state.allocatedDuringCancel == dds.size() &&
              allocator->statistics().allocatedBytes == 0);
        state = {.content = packed};

        auto decoded = pack.try_value()->read_texture(k_textureId);
        CHECK(decoded.has_value());
        CHECK(decoded.try_value()->bytes.empty() && decoded.try_value()->ddsBytes &&
              decoded.try_value()->mip_bytes().data() == state.destination + cue::k_ddsHeaderSize &&
              std::ranges::equal(decoded.try_value()->mip_bytes(), std::span(dds).subspan(cue::k_ddsHeaderSize)) &&
              allocator->statistics().allocatedBytes == dds.size());
        std::stop_source stop;
        static_cast<void>(stop.request_stop());
        const auto cancelled = pack.try_value()->read_texture(k_textureId, stop.get_token());
        CHECK(!cancelled.has_value() && cancelled.try_error()->operation == "AssetPack.cancelled" &&
              allocator->statistics().allocatedBytes == dds.size());
        const auto exhausted = pack.try_value()->read_texture(k_textureId);
        CHECK(!exhausted.has_value() && exhausted.try_error()->operation == "MemoryAllocator.capacity" &&
              allocator->statistics().allocatedBytes == dds.size());
        retained = decoded.take_value();
        auto copy = retained;
        retained = {};
        CHECK(copy.mip_bytes().data() == state.destination + cue::k_ddsHeaderSize &&
              allocator->statistics().allocatedBytes == dds.size());
        retained = std::move(copy);
    }
    CHECK(cue::validate_texture_data(retained).has_value() &&
          std::ranges::equal(retained.mip_bytes(), std::span(dds).subspan(cue::k_ddsHeaderSize)));
    return 0;
}

/// @brief V2／V3 の索引から依存閉包を取得し、V3 の起動 Scene を型付き ID から読む
int test_indexed_pack(cue::tests::TemporaryFiles &a_fixture, std::span<const std::byte> a_encodedModel,
                      bool a_hasScene)
{
    constexpr cue::MetallicRoughness surface{0.125f, 0.75f};
    const auto expectedSurface = a_hasScene ? std::optional{surface} : std::nullopt;
    auto materialText = material(k_textureId);
    if (expectedSurface)
    {
        materialText.replace(0, std::string_view("version=1\n").size(), "version=2\n");
        materialText += "metallic=0.125\nroughness=0.75\n";
    }
    const auto sceneText = "formatVersion=3\nsceneId=" + std::string(k_sceneId) + "\nname=Packed Scene\n";
    const std::array<std::byte, 152> texturePayload{}; // この試験では Texture 本文を遅延読込する
    const std::uint32_t entryCount = a_hasScene ? 4 : 3;
    const std::uint32_t dependencyCount = a_hasScene ? 4 : 2;
    const std::size_t entriesSize = 16 + entryCount * 72;
    const std::size_t firstPayload = entriesSize + dependencyCount * 4;
    std::vector<std::byte> bytes;
    append(bytes, a_hasScene ? "CUEPACK3" : "CUEPACK2");
    append(bytes, entryCount, 4);
    append(bytes, dependencyCount, 4);
    // 全 Payload を検証せずに索引だけ読めることを確認するため、型ごとに異なる長さを使う
    const auto addEntry = [&](std::string_view a_id, std::uint32_t a_kind, std::uint64_t a_offset,
                              std::size_t a_size, std::uint32_t a_start, std::uint32_t a_count,
                              std::uint32_t a_version = 1)
    {
        append(bytes, a_id);
        append(bytes, a_kind, 4);
        append(bytes, a_offset, 8);
        append(bytes, a_size, 8);
        append(bytes, a_version, 4);
        append(bytes, a_start, 4);
        append(bytes, a_count, 4);
        append(bytes, 0, 4);
    };
    addEntry(k_textureId, 1, firstPayload, texturePayload.size(), 0, 0);
    addEntry(k_materialId, 2, firstPayload + texturePayload.size(), materialText.size(), 0, 1,
             expectedSurface ? 2 : 1);
    addEntry(k_modelId, 3, firstPayload + texturePayload.size() + materialText.size(), a_encodedModel.size(), 1, 1);
    if (a_hasScene)
        addEntry(k_sceneId, 4, firstPayload + texturePayload.size() + materialText.size() + a_encodedModel.size(),
                 sceneText.size(), 2, 2);
    append(bytes, 0, 4);
    append(bytes, 1, 4);
    if (a_hasScene)
    {
        append(bytes, 1, 4);
        append(bytes, 2, 4);
    }
    bytes.insert(bytes.end(), texturePayload.begin(), texturePayload.end());
    append(bytes, materialText);
    bytes.insert(bytes.end(), a_encodedModel.begin(), a_encodedModel.end());
    if (a_hasScene)
        append(bytes, sceneText);

    auto path = a_fixture.root.join("Relocated/NewName.cuepak");
    auto &files = *a_fixture.files;
    CHECK(path.has_value() && files.write_all(*path.try_value(), bytes, true).has_value());
    auto pack = cue::AssetPack::open(files, *path.try_value());
    auto modelId = cue::AssetId::parse(k_modelId, cue::AssetKind::Model);
    auto wrongId = cue::AssetId::parse(k_modelId, cue::AssetKind::Texture);
    auto absentId = cue::AssetId::parse(k_otherId, cue::AssetKind::Texture);
    auto cubeId = cue::AssetId::parse(cue::k_cubeMeshId, cue::AssetKind::Model);
    auto sceneId = cue::AssetId::parse(k_sceneId, cue::AssetKind::Scene);
    auto wrongSceneId = cue::AssetId::parse(k_modelId, cue::AssetKind::Scene);
    CHECK(pack.has_value() && modelId.has_value() && wrongId.has_value() && absentId.has_value() && cubeId.has_value() &&
          sceneId.has_value() && wrongSceneId.has_value());
    CHECK(!pack.try_value()->uses_cooked_shaders());
    CHECK(!cue::AssetId::parse(cue::k_cubeMeshId, cue::AssetKind::Texture).has_value());
    auto model = pack.try_value()->lookup(*modelId.try_value());
    auto wrong = pack.try_value()->lookup(*wrongId.try_value());
    auto absent = pack.try_value()->lookup(*absentId.try_value());
    auto cube = pack.try_value()->lookup(*cubeId.try_value());
    CHECK(!wrong.has_value() && wrong.try_error()->operation.starts_with("AssetPack.type_mismatch:"));
    CHECK(!absent.has_value() && absent.try_error()->operation.starts_with("AssetPack.missing_asset:"));
    CHECK(cube.has_value() && (*cube.try_value())->id.is_builtin() && (*cube.try_value())->size == 0);
    CHECK(model.has_value() && (*model.try_value())->formatVersion == 1 && (*model.try_value())->dependencies.size() == 1);
    auto resolvedMaterial = pack.try_value()->lookup((*model.try_value())->dependencies.front());
    CHECK(resolvedMaterial.has_value() && (*resolvedMaterial.try_value())->id.text() == k_materialId &&
          (*resolvedMaterial.try_value())->dependencies.size() == 1 &&
          (*resolvedMaterial.try_value())->formatVersion == (expectedSurface ? 2u : 1u));
    auto resolvedTexture = pack.try_value()->lookup((*resolvedMaterial.try_value())->dependencies.front());
    CHECK(resolvedTexture.has_value() && (*resolvedTexture.try_value())->id.text() == k_textureId &&
          (*resolvedTexture.try_value())->offset == firstPayload && (*resolvedTexture.try_value())->size == 152);
    auto wrongScene = pack.try_value()->read_scene(*wrongSceneId.try_value());
    auto scene = pack.try_value()->read_scene(*sceneId.try_value());
    CHECK(!wrongScene.has_value() && wrongScene.try_error()->operation.starts_with("AssetPack.type_mismatch:"));
    if (a_hasScene)
    {
        const auto entry = pack.try_value()->lookup(*sceneId.try_value());
        CHECK(entry.has_value() && (*entry.try_value())->dependencies.size() == 2);
        CHECK((*entry.try_value())->dependencies[0].text() == k_materialId &&
              (*entry.try_value())->dependencies[1].text() == k_modelId);
        CHECK(scene.has_value() && std::ranges::equal(*scene.try_value(), std::as_bytes(std::span(sceneText))));
    }
    else
    {
        CHECK(!scene.has_value() && scene.try_error()->operation.starts_with("AssetPack.scene_missing:"));
    }

    auto allocator = cue::MemoryAllocator::create();
    CHECK(allocator.has_value());
    std::stop_source openStop;
    auto async = cue::AssetPack::open_async(files, *path.try_value(), **allocator.try_value(), openStop.get_token());
    CHECK(async.has_value() && async.try_value()->materials().size() == 1 && async.try_value()->models().size() == 1);
    const auto asyncModel = async.try_value()->read_model(k_modelId);
    CHECK(asyncModel.has_value() && asyncModel.try_value()->asset.materialAssetId == k_materialId &&
          asyncModel.try_value()->mesh.positions()[1].x == 1.0f);
    const auto asyncScene = async.try_value()->read_scene(*sceneId.try_value());
    CHECK(asyncScene.has_value() == a_hasScene);
    if (a_hasScene)
        CHECK(std::ranges::equal(*asyncScene.try_value(), std::as_bytes(std::span(sceneText))));
    const auto asyncTexture = async.try_value()->read_texture(k_textureId);
    CHECK(!asyncTexture.has_value() &&
          asyncTexture.try_error()->operation == "TextureDds.header:" + std::string(k_textureId));
    CHECK((*allocator.try_value())->statistics().allocatedBytes == 0);

    // 起動 Worker の停止後も Pack を維持し、後続の要求だけで取消と再読込を制御できる
    static_cast<void>(openStop.request_stop());
    const auto cancelled = async.try_value()->read_model(k_modelId);
    CHECK(!cancelled.has_value() && cancelled.try_error()->operation == "AssetPack.cancelled");
    std::stop_source requestStop;
    static_cast<void>(requestStop.request_stop());
    const auto cancelledRequest = async.try_value()->read_model(k_modelId, requestStop.get_token());
    CHECK(!cancelledRequest.has_value() && cancelledRequest.try_error()->operation == "AssetPack.cancelled");
    const auto retried = async.try_value()->read_model(k_modelId, {});
    CHECK(retried.has_value() && retried.try_value()->asset.materialAssetId == k_materialId);
    CHECK((*allocator.try_value())->statistics().allocatedBytes == 0);

    // Pack の Open では索引だけを確認し、Material 本文の破損はその ID を読んだ時だけ検出する
    auto lazy = cue::AssetPack::open_index_async(files, *path.try_value(), **allocator.try_value());
    CHECK(lazy.has_value() && lazy.try_value()->materials().empty() && lazy.try_value()->models().empty());
    const auto lazyMaterial = lazy.try_value()->read_material(k_materialId, {});
    CHECK(lazyMaterial.has_value() && lazyMaterial.try_value()->baseColorTexture == k_textureId &&
          lazyMaterial.try_value()->metallicRoughness == expectedSurface);
    auto invalidPayload = bytes;
    invalidPayload[firstPayload + texturePayload.size()] = std::byte{0};
    const auto brokenPath = a_fixture.root.join("InvalidPayload.cuepak");
    CHECK(brokenPath.has_value() && files.write_all(*brokenPath.try_value(), invalidPayload).has_value());
    auto broken = cue::AssetPack::open_index_async(files, *brokenPath.try_value(), **allocator.try_value());
    CHECK(broken.has_value() && broken.try_value()->read_model(k_modelId).has_value());
    CHECK(!broken.try_value()->read_material(k_materialId, {}).has_value());
    CHECK(broken.try_value()->read_scene(*sceneId.try_value(), {}).has_value() == a_hasScene);
    CHECK(!cue::AssetPack::open(files, *brokenPath.try_value()).has_value());
    CHECK((*allocator.try_value())->statistics().allocatedBytes == 0);

    // 不正な索引では Asset や依存関係を部分的に公開しない
    const auto reject = [&](std::string_view a_name, std::size_t a_offset, std::byte a_value,
                            std::string_view a_error)
    {
        auto invalid = bytes;
        invalid[a_offset] = a_value;
        auto file = a_fixture.root.join(a_name);
        if (!file.has_value() || !files.write_all(*file.try_value(), invalid).has_value())
            return false;
        auto result = cue::AssetPack::open(files, *file.try_value());
        return !result.has_value() && result.try_error()->operation.starts_with(a_error);
    };
    CHECK(reject("UnknownVersion.cuepak", 16 + 56, std::byte{2}, "AssetPack.format_version:"));
    CHECK(reject("WrongMaterialVersion.cuepak", 16 + 72 + 56,
                 expectedSurface ? std::byte{1} : std::byte{2}, "AssetPack.material_version"));
    CHECK(reject("BadRange.cuepak", 16 + 40, std::byte{0}, "AssetPack.entry"));
    CHECK(reject("BadDependencyIndex.cuepak", entriesSize, static_cast<std::byte>(entryCount),
                 "AssetPack.dependency_index"));
    CHECK(reject("WrongDependency.cuepak", entriesSize + 4, std::byte{0}, "AssetPack.dependency_mismatch:"));
    const auto wrongDependencyPath = a_fixture.root.join("WrongDependency.cuepak");
    CHECK(wrongDependencyPath.has_value());
    const auto wrongDependency =
        cue::AssetPack::open_index_async(files, *wrongDependencyPath.try_value(), **allocator.try_value());
    CHECK(wrongDependency.has_value());
    const auto mismatchedModel = wrongDependency.try_value()->read_model(k_modelId);
    CHECK(!mismatchedModel.has_value() &&
          mismatchedModel.try_error()->operation.starts_with("AssetPack.dependency_mismatch:"));
    CHECK(reject("MissingDependency.cuepak", 16, std::byte{'1'}, "AssetPack.missing_dependency:"));
    if (a_hasScene)
    {
        // Game UI の画像に使う Texture は Scene の直接依存として Pack Index に登録できる
        auto withTexture = bytes;
        withTexture[entriesSize + 8] = std::byte{0};
        const auto texturedScenePath = a_fixture.root.join("SceneDependsOnTexture.cuepak");
        CHECK(texturedScenePath.has_value() && files.write_all(*texturedScenePath.try_value(), withTexture).has_value());
        const auto texturedPack = cue::AssetPack::open(files, *texturedScenePath.try_value());
        CHECK(texturedPack.has_value());
        const auto texturedScene = texturedPack.try_value()->lookup(*sceneId.try_value());
        CHECK(texturedScene.has_value() && (*texturedScene.try_value())->dependencies.front().kind() == cue::AssetKind::Texture);
        CHECK(reject("DuplicateSceneDependency.cuepak", entriesSize + 12, std::byte{1}, "AssetPack.dependency_index"));
        CHECK(reject("SceneInLegacyVersion.cuepak", 7, std::byte{'2'}, "AssetPack.entry"));
    }
    auto duplicate = bytes;
    std::ranges::copy(std::span{bytes}.subspan(16, 36), duplicate.begin() + 16 + 72);
    auto duplicatePath = a_fixture.root.join("DuplicateId.cuepak");
    CHECK(duplicatePath.has_value() && files.write_all(*duplicatePath.try_value(), duplicate).has_value());
    CHECK(!cue::AssetPack::open(files, *duplicatePath.try_value()).has_value());
    return 0;
}

/// @brief Renderer の検証を必要としない、外枠だけが有効な DXBC を Shader Fixture に使う
std::vector<std::byte> shader_payload(std::string_view a_key)
{
    std::vector<std::byte> bytes;
    append(bytes, a_key.size(), 4);
    append(bytes, a_key);
    append(bytes, "DXBC");
    bytes.resize(bytes.size() + 16); // Container Hash
    append(bytes, 1, 4);
    append(bytes, 45, 4);
    append(bytes, 1, 4);
    append(bytes, 36, 4);
    append(bytes, "DXIL");
    append(bytes, 1, 4);
    append(bytes, 0, 1);
    return bytes;
}

/// @brief V4 の Shader を Key 順に読み、版・重複・破損を利用側に伝える
int test_shader_pack()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    constexpr std::string_view vertexKey = "Hlsl/StaticMesh.hlsl|vs_main|vs_6_0|";
    constexpr std::string_view pixelKey = "Hlsl/StaticMesh.hlsl|ps_main|ps_6_0|";
    const auto vertex = shader_payload(vertexKey);
    const auto pixel = shader_payload(pixelKey);
    constexpr std::size_t firstOffset = 16 + 2 * 72;
    const auto secondOffset = firstOffset + vertex.size();
    std::vector<std::byte> bytes;
    append(bytes, "CUEPACK4");
    append(bytes, 2, 4);
    append(bytes, 0, 4);
    const auto addEntry = [&](std::string_view a_id, std::size_t a_offset, std::size_t a_size)
    {
        append(bytes, a_id);
        append(bytes, 5, 4);
        append(bytes, a_offset, 8);
        append(bytes, a_size, 8);
        append(bytes, 1, 4);
        bytes.resize(bytes.size() + 12); // Shader の依存は空
    };
    addEntry(k_textureId, firstOffset, vertex.size());
    addEntry(k_materialId, secondOffset, pixel.size());
    bytes.insert(bytes.end(), vertex.begin(), vertex.end());
    bytes.insert(bytes.end(), pixel.begin(), pixel.end());

    const auto load = [&](std::string_view a_name, std::span<const std::byte> a_data)
    {
        const auto path = fixture.root.join(a_name);
        if (!path.has_value())
            return cue::Result<cue::AssetPack>::failure(*path.try_error());
        auto written = files.write_all(*path.try_value(), a_data);
        return written.has_value() ? cue::AssetPack::open(files, *path.try_value())
                                   : cue::Result<cue::AssetPack>::failure(*written.try_error());
    };
    auto pack = load("Shaders.cuepak", bytes);
    CHECK(pack.has_value() && pack.try_value()->uses_cooked_shaders());
    const auto typed = cue::AssetId::parse(k_textureId, cue::AssetKind::Shader);
    CHECK(typed.has_value() && pack.try_value()->lookup(*typed.try_value()).has_value());
    const auto shaders = pack.try_value()->read_shaders();
    CHECK(shaders.has_value() && shaders.try_value()->size() == 2);
    CHECK((*shaders.try_value())[0].key == pixelKey && (*shaders.try_value())[1].key == vertexKey);
    CHECK(std::ranges::equal((*shaders.try_value())[1].bytecode, std::span{vertex}.subspan(4 + vertexKey.size())));

    auto allocator = cue::MemoryAllocator::create();
    const auto shaderPath = fixture.root.join("Shaders.cuepak");
    CHECK(allocator.has_value() && shaderPath.has_value());
    const auto async = cue::AssetPack::open_index_async(files, *shaderPath.try_value(), **allocator.try_value());
    CHECK(async.has_value() && async.try_value()->uses_cooked_shaders());
    const auto asyncShaders = async.try_value()->read_shaders();
    CHECK(asyncShaders.has_value() && asyncShaders.try_value()->size() == 2 &&
          (*asyncShaders.try_value())[1].key == vertexKey &&
          (*asyncShaders.try_value())[1].bytecode == (*shaders.try_value())[1].bytecode);
    CHECK((*allocator.try_value())->statistics().allocatedBytes == 0);

    auto invalid = bytes;
    invalid[7] = std::byte{'3'};
    CHECK(!load("ShaderInV3.cuepak", invalid).has_value());
    invalid = bytes;
    invalid[firstOffset + 4 + vertexKey.size() + 32] = std::byte{0xff};
    auto corrupt = load("CorruptShader.cuepak", invalid);
    CHECK(corrupt.has_value());
    const auto rejected = corrupt.try_value()->read_shaders();
    CHECK(!rejected.has_value() && rejected.try_error()->operation == "AssetPack.shader_bytecode:" + std::string(vertexKey));
    invalid = bytes;
    std::ranges::copy(std::as_bytes(std::span{vertexKey}), invalid.begin() + secondOffset + 4);
    auto duplicate = load("DuplicateShader.cuepak", invalid);
    CHECK(duplicate.has_value());
    const auto duplicateShaders = duplicate.try_value()->read_shaders();
    CHECK(!duplicateShaders.has_value() &&
          duplicateShaders.try_error()->operation.starts_with("AssetPack.duplicate_shader_key:"));

    // 欠損しても Cook 済み経路を示す。どの Shader が不足するかは利用側が照合する
    std::vector<std::byte> empty;
    append(empty, "CUEPACK4");
    empty.resize(16);
    auto missing = load("MissingShaders.cuepak", empty);
    CHECK(missing.has_value() && missing.try_value()->uses_cooked_shaders());
    const auto missingShaders = missing.try_value()->read_shaders();
    CHECK(missingShaders.has_value() && missingShaders.try_value()->empty());
    return 0;
}

/// @brief Model の参照と全 Geometry を Content と製品パックの両方から読み直す
int test_model_asset()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    auto path = fixture.root.join("Fixture.cuemodel");
    auto packPath = fixture.root.join("Assets.cuepak");
    CHECK(path.has_value() && packPath.has_value());
    cue::MeshDescriptor triangle;
    triangle.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    triangle.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    triangle.uv0 = {{0, 0}, {1, 0}, {0, 1}};
    triangle.indices = std::vector<std::uint16_t>{0, 1, 2};
    auto mesh = cue::MeshData::create(std::move(triangle));
    CHECK(mesh.has_value());
    auto encoded = cue::encode_model_asset(k_modelId, k_materialId, *mesh.try_value());
    CHECK(encoded.has_value() && encoded.try_value()->size() == 198);
    CHECK(!cue::encode_model_asset(k_modelId, k_modelId, *mesh.try_value()).has_value());
    auto malformed = *encoded.try_value();
    malformed.pop_back();
    CHECK(!cue::decode_model_asset(malformed).has_value());
    malformed = *encoded.try_value();
    malformed.back() = std::byte{0xff};
    CHECK(!cue::decode_model_asset(malformed).has_value());
    CHECK(files.write_all(*path.try_value(), *encoded.try_value()).has_value());
    const auto materialText = "version=1\nassetId=" + std::string(k_materialId) +
                              "\ntype=Material\nbaseColor=1,1,1,1\n";
    auto missing = cue::AssetCatalog::load(files, fixture.root);
    CHECK(!missing.has_value() && missing.try_error()->operation.starts_with("AssetCatalog.missing_material:"));
    CHECK(write(files, fixture.root, "Fixture.cuemat", materialText));
    // Inspector からの粒子用の割当を保存し、型の取り違えは既存の保存内容を壊さずに拒否する
    const auto effectPath = fixture.root.join("Mesh.cuefx");
    CHECK(effectPath.has_value());
    auto effect = cue::create_effect_asset(files, fixture.root, *effectPath.try_value(), k_otherId);
    CHECK(effect.has_value());
    auto &particle = effect.try_value()->emitters.front();
    particle.renderMode = cue::EffectRenderMode::Mesh;
    particle.modelAssetId = k_modelId;
    particle.materialAssetId = k_materialId;
    CHECK(cue::save_effect_asset(files, fixture.root, *effect.try_value()).has_value());
    auto wrong = *effect.try_value();
    std::swap(wrong.emitters.front().modelAssetId, wrong.emitters.front().materialAssetId);
    CHECK(!cue::save_effect_asset(files, fixture.root, wrong).has_value());
    wrong.emitters.front().modelAssetId.reset();
    CHECK(!cue::save_effect_asset(files, fixture.root, wrong).has_value());
    auto catalog = cue::AssetCatalog::load(files, fixture.root);
    CHECK(catalog.has_value() && catalog.try_value()->models().size() == 1);
    CHECK(catalog.try_value()->effects().size() == 1 &&
          catalog.try_value()->effects().front().emitters == effect.try_value()->emitters);
    auto found = catalog.try_value()->model(k_modelId);
    CHECK(found.has_value() && (*found.try_value())->source.utf8() == path.try_value()->utf8() &&
          (*found.try_value())->materialAssetId == k_materialId);
    auto wrongType = catalog.try_value()->material(k_modelId);
    CHECK(!wrongType.has_value() && wrongType.try_error()->operation.starts_with("AssetCatalog.type_mismatch"));
    auto decoded = cue::read_model_asset(files, (*found.try_value())->source);
    CHECK(decoded.has_value() && decoded.try_value()->mesh.uv0().size() == 3 &&
          decoded.try_value()->mesh.uv0()[2].y == 1.0f && decoded.try_value()->asset.meshes.empty() &&
          decoded.try_value()->asset.materialSlots.empty());

    // Cook の順序と参照を再現し、異なる Payload を扱う同じ Pack に Model を置く
    std::vector<std::byte> pack;
    append(pack, "CUEPACK1");
    append(pack, 2, 4);
    append(pack, 0, 4);
    constexpr auto payloadOffset = 16 + 2 * 56;
    append(pack, k_materialId);
    append(pack, 2, 4);
    append(pack, payloadOffset, 8);
    append(pack, materialText.size(), 8);
    append(pack, k_modelId);
    append(pack, 3, 4);
    append(pack, payloadOffset + materialText.size(), 8);
    append(pack, encoded.try_value()->size(), 8);
    append(pack, materialText);
    pack.insert(pack.end(), encoded.try_value()->begin(), encoded.try_value()->end());
    CHECK(files.write_all(*packPath.try_value(), pack).has_value());
    auto opened = cue::AssetPack::open(files, *packPath.try_value());
    CHECK(opened.has_value() && opened.try_value()->models().size() == 1 &&
          opened.try_value()->models().front().assetId == k_modelId);
    CHECK(!opened.try_value()->read_model(k_materialId).has_value());
    auto loaded = opened.try_value()->read_model(k_modelId);
    CHECK(loaded.has_value() && loaded.try_value()->asset.materialAssetId == k_materialId &&
          loaded.try_value()->mesh.positions()[1].x == 1.0f &&
          std::ranges::equal(loaded.try_value()->mesh.indices16(), mesh.try_value()->indices16()));
    auto legacyId = cue::AssetId::parse(k_modelId, cue::AssetKind::Model);
    CHECK(legacyId.has_value());
    auto legacyEntry = opened.try_value()->lookup(*legacyId.try_value());
    CHECK(legacyEntry.has_value() && (*legacyEntry.try_value())->dependencies.size() == 1 &&
          (*legacyEntry.try_value())->dependencies.front().text() == k_materialId);
    // 旧 Pack の索引に依存がなくても、要求した Model 本文から Material を解決できる
    const auto allocator = cue::MemoryAllocator::create();
    CHECK(allocator.has_value());
    auto lazy = cue::AssetPack::open_index_async(files, *packPath.try_value(), **allocator.try_value());
    CHECK(lazy.has_value());
    const auto lazyEntry = lazy.try_value()->lookup(*legacyId.try_value());
    CHECK(lazyEntry.has_value() && (*lazyEntry.try_value())->dependencies.empty());
    const auto lazyModel = lazy.try_value()->read_model(k_modelId, {});
    CHECK(lazyModel.has_value() && lazyModel.try_value()->asset.materialAssetId == k_materialId);
    const auto lazyMaterial = lazy.try_value()->read_material(k_materialId, {});
    CHECK(lazyMaterial.has_value() && lazyMaterial.try_value()->assetId == k_materialId);
    if (auto tested = test_indexed_pack(fixture, *encoded.try_value(), false); tested != 0)
        return tested;
    return test_indexed_pack(fixture, *encoded.try_value(), true);
}

/// @brief V5 の Skin は Geometry と同じ順に復元され、製品 Pack でも Clip を取得できる
int test_skinned_mesh_asset()
{
    auto skin = std::make_shared<cue::SkinnedMeshData>();
    skin->joints = {{"Root", -1}, {"Arm", 0}};
    skin->joints[1].inverseBind = cue::math::translation_matrix(cue::math::float3{-1, 0, 0});
    cue::AnimationClipDesc clip{"Wave", 1.0f, std::vector<cue::AnimationTrackDesc>(2)};
    clip.tracks[1].translations = {{0.0f, {1, 0, 0}}, {1.0f, {2, 0, 0}}};
    clip.tracks[1].rotations = {{0.0f, {}}, {1.0f, {0, 0, 1, 0}}};
    skin->clips.push_back(std::move(clip));
    skin->vertices = {{{0, 1, 0, 0}, {0.75f, 0.25f, 0, 0}}, {{0, 1, 0, 0}, {0, 1, 0, 0}},
                      {{0, 1, 0, 0}, {0.25f, 0.75f, 0, 0}}};
    cue::MeshDescriptor geometry;
    geometry.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    geometry.indices = std::vector<std::uint16_t>{0, 1, 2};
    geometry.skin = skin;
    const auto mesh = cue::MeshData::create(geometry);
    CHECK(mesh.has_value());
    const std::array<std::uint32_t, 3> remap{2, 0, 1};
    const auto remapped = mesh.try_value()->remap_vertices(remap, {1, 2, 0});
    CHECK(remapped.has_value() && remapped.try_value()->skin()->vertices.front().weights[1] == 0.75f);

    cue::ModelAsset model{std::string(k_modelId), {}, std::nullopt,
        {{"Mesh", 0, 3, {{0, 3, "default"}}}}, {{"default", "Default", std::nullopt}}};
    const auto encoded = cue::encode_model_asset(model, *mesh.try_value());
    CHECK(encoded.has_value());
    const auto decoded = cue::decode_model_asset(*encoded.try_value());
    CHECK(decoded.has_value() && decoded.try_value()->asset.isSkinned &&
          cue::model_asset_format_version(decoded.try_value()->asset) == 5);
    const auto &loaded = decoded.try_value()->mesh.skin();
    CHECK(loaded && loaded->joints.size() == 2 && loaded->joints[1].parent == 0 &&
          loaded->joints[1].inverseBind == skin->joints[1].inverseBind &&
          loaded->clips.front().tracks[1].translations.back().value.x == 2.0f &&
          loaded->clips.front().tracks[1].rotations.back().value.z == 1.0f &&
          loaded->vertices[2].weights[1] == 0.75f);

    auto corrupted = *encoded.try_value();
    corrupted.pop_back();
    CHECK(!cue::decode_model_asset(corrupted).has_value());
    corrupted = *encoded.try_value();
    // 最後の Vertex の最初の Joint を存在しない値に差し替える
    corrupted[corrupted.size() - 24] = std::byte{127};
    CHECK(!cue::decode_model_asset(corrupted).has_value());
    model.lodLevels.emplace_back(1.0f, 0.5f);
    CHECK(!cue::encode_model_asset(model, *mesh.try_value()).has_value());

    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    const auto path = fixture.root.join("Skinned.cuemodel");
    CHECK(path.has_value() && files.write_all(*path.try_value(), *encoded.try_value()).has_value());
    const auto header = cue::read_model_asset_header(files, *path.try_value());
    CHECK(header.has_value() && header.try_value()->formatVersion == 5 &&
          header.try_value()->fileSize == encoded.try_value()->size());
    std::vector<std::byte> pack;
    append(pack, "CUEPACK2");
    append(pack, 1, 4);
    append(pack, 0, 4);
    append(pack, k_modelId);
    append(pack, 3, 4);
    append(pack, 16 + 72, 8);
    append(pack, encoded.try_value()->size(), 8);
    append(pack, 5, 4);
    append(pack, 0, 4);
    append(pack, 0, 4);
    append(pack, 0, 4);
    pack.insert(pack.end(), encoded.try_value()->begin(), encoded.try_value()->end());
    const auto packPath = fixture.root.join("Skinned.cuepak");
    CHECK(packPath.has_value() && files.write_all(*packPath.try_value(), pack).has_value());
    auto assetPack = cue::AssetPack::open(files, *packPath.try_value());
    CHECK(assetPack.has_value() && assetPack.try_value()->models().front().isSkinned);
    const auto packed = assetPack.try_value()->read_model(k_modelId, {});
    CHECK(packed.has_value() && packed.try_value()->mesh.skin() &&
          packed.try_value()->mesh.skin()->clips.front().name == "Wave");
    const auto modelKey = cue::AssetId::parse(k_modelId, cue::AssetKind::Model);
    const auto fontKey = cue::AssetId::parse(k_textureId, cue::AssetKind::Font);
    CHECK(modelKey.has_value() && fontKey.has_value());
    CHECK(!assetPack.try_value()->read_skeleton(*fontKey.try_value()).has_value());
    CHECK(!assetPack.try_value()->read_clip(*modelKey.try_value(), "Missing").has_value());
    std::weak_ptr<const cue::AnimationClipDesc> clipLease;
    {
        const auto clip = assetPack.try_value()->read_clip(*modelKey.try_value(), "Wave");
        CHECK(clip.has_value() && (*clip.try_value())->name == "Wave");
        clipLease = *clip.try_value();
    }
    CHECK(clipLease.expired());

    // 2 字分の A8。旧 Pack の型、未対応バージョン、欠損字形を区別して検証する
    std::vector<std::byte> font;
    append(font, "CUEPACK8");
    append(font, 1, 4);
    append(font, 0, 4);
    append(font, k_textureId);
    append(font, 10, 4);
    append(font, 88, 8);
    append(font, 20, 8);
    append(font, 1, 4);
    append(font, 0, 8);
    append(font, 0, 4);
    append(font, 65, 4);
    append(font, 2, 4);
    append(font, 1, 4);
    append(font, 2, 4);
    append(font, 0x00ff00ff, 4);
    const auto fontPath = fixture.root.join("Glyphs.cuepak");
    CHECK(fontPath.has_value() && files.write_all(*fontPath.try_value(), font).has_value());
    std::weak_ptr<const cue::BitmapFont> fontLease;
    {
        const auto media = cue::AssetPack::open(files, *fontPath.try_value());
        CHECK(media.has_value() && !media.try_value()->read_font(*modelKey.try_value()).has_value());
        const auto loadedFont = media.try_value()->read_font(*fontKey.try_value());
        CHECK(loadedFont.has_value());
        fontLease = *loadedFont.try_value();
        const auto glyph = (*loadedFont.try_value())->glyph(U'B');
        CHECK(glyph.size() == 2 && glyph[0] == std::byte{255} && glyph[1] == std::byte{0});
        CHECK((*loadedFont.try_value())->glyph(U'C').empty());
    }
    CHECK(fontLease.expired());
    font[72] = std::byte{2};
    CHECK(files.write_all(*fontPath.try_value(), font).has_value());
    CHECK(!cue::AssetPack::open(files, *fontPath.try_value()).has_value());
    font[72] = std::byte{1};
    font[7] = std::byte{0x37};
    CHECK(files.write_all(*fontPath.try_value(), font).has_value());
    CHECK(!cue::AssetPack::open(files, *fontPath.try_value()).has_value());
    return 0;
}

/// @brief V2 の共有 Geometry と Slot の復元、全 Material 依存の索引照合を確認する
int test_multi_mesh_asset()
{
    constexpr std::string_view secondSlot = "1736249e-72db-452a-9081-98fa400dc5d2";
    constexpr std::string_view thirdSlot = "45bec29b-77e4-42ec-92c0-f67adfad7f1d";
    cue::ModelAsset asset{std::string(k_modelId), {}, std::nullopt,
        {{"第一メッシュ", 0, 3, {{0, 3, "default"}, {3, 3, std::string(secondSlot)}}},
         {"第二メッシュ", 3, 3, {{6, 3, std::string(thirdSlot)}}}},
        {{"default", "Default", std::string(k_materialId)},
         {std::string(secondSlot), "別の素材", std::string(k_otherId)},
         {std::string(thirdSlot), "同じ素材", std::string(k_otherId)}}};
    cue::MeshDescriptor geometry;
    geometry.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {2, 0, 0}, {3, 0, 0}, {2, 1, 0}};
    geometry.indices = std::vector<std::uint16_t>{0, 1, 2, 0, 2, 1, 3, 4, 5};
    auto mesh = cue::MeshData::create(std::move(geometry));
    CHECK(mesh.has_value());
    auto encoded = cue::encode_model_asset(asset, *mesh.try_value());
    CHECK(encoded.has_value());
    auto decoded = cue::decode_model_asset(*encoded.try_value());
    CHECK(decoded.has_value() && !decoded.try_value()->asset.materialAssetId &&
          decoded.try_value()->asset.meshes == asset.meshes &&
          decoded.try_value()->asset.materialSlots == asset.materialSlots &&
          std::ranges::equal(decoded.try_value()->mesh.indices16(), mesh.try_value()->indices16()));

    auto invalid = asset;
    invalid.meshes[1].submeshes[0].firstIndex = 3;
    CHECK(!cue::encode_model_asset(invalid, *mesh.try_value()).has_value());
    invalid = asset;
    invalid.materialSlots[1].id = "default";
    CHECK(!cue::encode_model_asset(invalid, *mesh.try_value()).has_value());
    invalid = asset;
    invalid.meshes[0].name = "Name\xC2\x85";
    CHECK(!cue::encode_model_asset(invalid, *mesh.try_value()).has_value());
    auto malformed = *encoded.try_value();
    malformed[malformed.size() - 2] = std::byte{0}; // Model 内では有効だが、本来の Mesh の範囲外
    auto crossed = cue::decode_model_asset(malformed);
    CHECK(!crossed.has_value() && crossed.try_error()->operation == "ModelAsset.cross_mesh_index");
    malformed = *encoded.try_value();
    malformed[96] ^= std::byte{1}; // Header と Geometry の境界をずらす
    CHECK(!cue::decode_model_asset(malformed).has_value());

    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    auto path = fixture.root.join("Multi.cuemodel");
    CHECK(path.has_value() && files.write_all(*path.try_value(), *encoded.try_value()).has_value());
    auto header = cue::read_model_asset_header(files, *path.try_value());
    CHECK(header.has_value() && header.try_value()->formatVersion == 2 &&
          header.try_value()->fileSize == encoded.try_value()->size() &&
          header.try_value()->bytes.size() + mesh.try_value()->positions().size_bytes() +
          mesh.try_value()->indices16().size_bytes() == encoded.try_value()->size() &&
          header.try_value()->asset.meshes == asset.meshes);
    const auto materialText = [](std::string_view a_id)
    {
        return "version=1\nassetId=" + std::string(a_id) + "\ntype=Material\nbaseColor=1,1,1,1\n";
    };
    const auto first = materialText(k_otherId);
    const auto second = materialText(k_materialId);
    CHECK(write(files, fixture.root, "Second.cuemat", second));
    auto missing = cue::AssetCatalog::load(files, fixture.root);
    CHECK(!missing.has_value() && missing.try_error()->operation.starts_with("AssetCatalog.missing_material:"));
    CHECK(write(files, fixture.root, "First.cuemat", first));
    auto catalog = cue::AssetCatalog::load(files, fixture.root);
    CHECK(catalog.has_value() && catalog.try_value()->models().front().materialSlots == asset.materialSlots);

    // 二つの Slot が共有する Material は索引上で一度だけ記録する
    const auto makePack = [&](bool a_hasBothDependencies, std::span<const std::byte> a_modelBytes,
                              std::uint32_t a_modelVersion)
    {
        std::vector<std::byte> bytes;
        const auto count = a_hasBothDependencies ? 2u : 1u;
        auto offset = 16u + 3u * 72u + count * 4u;
        append(bytes, "CUEPACK2");
        append(bytes, 3, 4);
        append(bytes, count, 4);
        const auto addEntry = [&](std::string_view a_id, std::uint32_t a_kind, std::size_t a_size,
                                  std::uint32_t a_version, std::uint32_t a_dependencies)
        {
            append(bytes, a_id);
            append(bytes, a_kind, 4);
            append(bytes, offset, 8);
            append(bytes, a_size, 8);
            append(bytes, a_version, 4);
            append(bytes, 0, 4);
            append(bytes, a_dependencies, 4);
            append(bytes, 0, 4);
            offset += static_cast<std::uint32_t>(a_size);
        };
        addEntry(k_otherId, 2, first.size(), 1, 0);
        addEntry(k_materialId, 2, second.size(), 1, 0);
        addEntry(k_modelId, 3, a_modelBytes.size(), a_modelVersion, count);
        append(bytes, 0, 4);
        if (a_hasBothDependencies)
            append(bytes, 1, 4);
        append(bytes, first);
        append(bytes, second);
        bytes.insert(bytes.end(), a_modelBytes.begin(), a_modelBytes.end());
        return bytes;
    };
    auto packed = fixture.root.join("Multi.cuepak");
    CHECK(packed.has_value() && files.write_all(*packed.try_value(), makePack(true, *encoded.try_value(), 2)).has_value());
    auto opened = cue::AssetPack::open(files, *packed.try_value());
    CHECK(opened.has_value() && opened.try_value()->models().front().meshes == asset.meshes);
    auto modelId = cue::AssetId::parse(k_modelId, cue::AssetKind::Model);
    CHECK(modelId.has_value());
    auto entry = opened.try_value()->lookup(*modelId.try_value());
    CHECK(entry.has_value() && (*entry.try_value())->formatVersion == 2 &&
          (*entry.try_value())->dependencies.size() == 2 && (*entry.try_value())->dependencies[0].text() == k_otherId &&
          (*entry.try_value())->dependencies[1].text() == k_materialId);
    auto loaded = opened.try_value()->read_model(k_modelId);
    CHECK(loaded.has_value() && loaded.try_value()->asset.materialSlots == asset.materialSlots);

    auto omitted = fixture.root.join("MissingIndexDependency.cuepak");
    CHECK(omitted.has_value() &&
          files.write_all(*omitted.try_value(), makePack(false, *encoded.try_value(), 2)).has_value());
    auto rejected = cue::AssetPack::open(files, *omitted.try_value());
    CHECK(!rejected.has_value() && rejected.try_error()->operation.starts_with("AssetPack.dependency_mismatch:"));
    auto allocator = cue::MemoryAllocator::create();
    CHECK(allocator.has_value());
    auto lazy = cue::AssetPack::open_index_async(files, *omitted.try_value(), **allocator.try_value());
    CHECK(lazy.has_value());
    auto incomplete = lazy.try_value()->read_model(k_modelId, {});
    CHECK(!incomplete.has_value() && incomplete.try_error()->operation.starts_with("AssetPack.dependency_mismatch:"));

    // 設定保存は既存の Material と Geometry を保持し、製品パックも設定値を所有する
    const std::vector<cue::ModelLodLevel> levels{{6.0f, 0.5f}, {15.0f, 0.25f}, {45.0f, 0.04f}, {100.0f, 0.005f}};
    CHECK(cue::set_model_lod_levels(files, fixture.root, *path.try_value(), levels).has_value());
    const auto enabled = cue::read_model_asset(files, *path.try_value());
    CHECK(enabled.has_value() && enabled.try_value()->asset.lodLevels == levels &&
          enabled.try_value()->asset.materialSlots == asset.materialSlots &&
          std::ranges::equal(enabled.try_value()->mesh.indices16(), mesh.try_value()->indices16()));
    const auto v3Bytes = files.read_all(*path.try_value());
    const auto v3Header = cue::read_model_asset_header(files, *path.try_value());
    CHECK(v3Bytes.has_value() && v3Header.has_value() && v3Header.try_value()->formatVersion == 3 &&
          v3Header.try_value()->asset.lodLevels == levels);
    auto invalidLevels = levels;
    invalidLevels[1].switchDistanceMeters = invalidLevels[0].switchDistanceMeters;
    CHECK(!cue::set_model_lod_levels(files, fixture.root, *path.try_value(), invalidLevels).has_value());
    invalidLevels = levels;
    invalidLevels.back().triangleRatio = std::numeric_limits<float>::infinity();
    CHECK(!cue::set_model_lod_levels(files, fixture.root, *path.try_value(), invalidLevels).has_value());
    invalidLevels = levels;
    invalidLevels[2].triangleRatio = invalidLevels[1].triangleRatio;
    CHECK(!cue::is_valid_model_lod_levels(invalidLevels));
    auto invalidBytes = *v3Bytes.try_value();
    invalidBytes[108] = std::byte{5};
    CHECK(!cue::decode_model_asset(invalidBytes).has_value());
    invalidBytes = *v3Bytes.try_value();
    const auto distanceOffset = v3Header.try_value()->bytes.size() - levels.size() * 2 * sizeof(float);
    std::fill_n(invalidBytes.begin() + distanceOffset, sizeof(float), std::byte{});
    CHECK(!cue::decode_model_asset(invalidBytes).has_value());

    auto v3Pack = fixture.root.join("ModelLod.cuepak");
    CHECK(v3Pack.has_value() &&
          files.write_all(*v3Pack.try_value(), makePack(true, *v3Bytes.try_value(), 3)).has_value());
    auto v3Eager = cue::AssetPack::open(files, *v3Pack.try_value());
    CHECK(v3Eager.has_value() && v3Eager.try_value()->models().front().lodLevels == levels);
    auto v3Lazy = cue::AssetPack::open_index_async(files, *v3Pack.try_value(), **allocator.try_value());
    CHECK(v3Lazy.has_value());
    const auto v3Model = v3Lazy.try_value()->read_model(k_modelId, {});
    CHECK(v3Model.has_value() && v3Model.try_value()->asset.lodLevels == levels);

    // 段別の統合方法を Geometry と独立して保存し、製品の同期・遅延読込みでも復元する
    auto weldLevels = levels;
    weldLevels[0].vertexWeld = cue::ModelLodVertexWeld::None;
    weldLevels[2].vertexWeld = cue::ModelLodVertexWeld::PositionOnly;
    CHECK(cue::set_model_lod_levels(files, fixture.root, *path.try_value(), weldLevels).has_value());
    const auto v4Bytes = files.read_all(*path.try_value());
    const auto v4Header = cue::read_model_asset_header(files, *path.try_value());
    CHECK(v4Bytes.has_value() && v4Header.has_value() && v4Header.try_value()->formatVersion == 4 &&
          v4Header.try_value()->asset.lodLevels == weldLevels);
    CHECK(v4Bytes.try_value()->size() == v3Bytes.try_value()->size() + levels.size() * sizeof(std::uint32_t));
    const auto v4Model = cue::read_model_asset(files, *path.try_value());
    CHECK(v4Model.has_value() && v4Model.try_value()->asset.lodLevels == weldLevels &&
          v4Model.try_value()->asset.materialSlots == asset.materialSlots &&
          std::ranges::equal(v4Model.try_value()->mesh.indices16(), mesh.try_value()->indices16()));
    auto v4Pack = fixture.root.join("ModelLodWeld.cuepak");
    CHECK(v4Pack.has_value() &&
          files.write_all(*v4Pack.try_value(), makePack(true, *v4Bytes.try_value(), 4)).has_value());
    const auto v4Eager = cue::AssetPack::open(files, *v4Pack.try_value());
    CHECK(v4Eager.has_value() && v4Eager.try_value()->models().front().lodLevels == weldLevels);
    const auto v4Lazy = cue::AssetPack::open_index_async(files, *v4Pack.try_value(), **allocator.try_value());
    CHECK(v4Lazy.has_value());
    const auto v4PackedModel = v4Lazy.try_value()->read_model(k_modelId, {});
    CHECK(v4PackedModel.has_value() && v4PackedModel.try_value()->asset.lodLevels == weldLevels);
    invalidLevels = weldLevels;
    invalidLevels[0].vertexWeld = static_cast<cue::ModelLodVertexWeld>(255);
    CHECK(!cue::is_valid_model_lod_levels(invalidLevels));
    CHECK(!cue::set_model_lod_levels(files, fixture.root, *path.try_value(), invalidLevels).has_value());
    invalidBytes = *v4Bytes.try_value();
    invalidBytes[v4Header.try_value()->bytes.size() - sizeof(std::uint32_t)] = std::byte{255};
    CHECK(!cue::decode_model_asset(invalidBytes).has_value());

    CHECK(cue::set_model_lod_levels(files, fixture.root, *path.try_value(), {}).has_value());
    const auto reverted = files.read_all(*path.try_value());
    CHECK(reverted.has_value() && *reverted.try_value() == *encoded.try_value());
    return 0;
}
/// @brief Material v3／v4 の Texture 参照と、Mask の元設定・上書きを Pack から復元する
int test_material_map_pack()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    // Base Color と Map は本文に書く順番と逆の ID 順で索引に入る
    auto definition = material(k_otherId);
    definition[8] = '3';
    definition += "metallic=0.125\nroughness=0.75\nmetallicRoughnessTexture=" + std::string(k_textureId) + '\n';
    const std::array<std::byte, 152> texture{}; // Texture 本文はこの試験では読まない
    const auto makePack = [&](std::string_view a_definition, std::uint32_t a_version, bool a_hasBothTextures)
    {
        const auto number = a_hasBothTextures ? 2u : 1u;
        std::vector<std::byte> bytes;
        append(bytes, "CUEPACK2");
        append(bytes, 3, 4);
        append(bytes, number, 4);
        std::size_t offset = 16u + 3u * 72u + number * 4u;
        const auto add = [&](std::string_view a_id, std::uint32_t a_kind, std::uint32_t a_format, std::size_t a_size,
                             std::uint32_t a_dependencies)
        {
            append(bytes, a_id);
            append(bytes, a_kind, 4);
            append(bytes, offset, 8);
            append(bytes, a_size, 8);
            append(bytes, a_format, 4);
            append(bytes, 0, 4);
            append(bytes, a_dependencies, 4);
            append(bytes, 0, 4);
            offset += a_size;
        };
        add(k_textureId, 1, 1, texture.size(), 0);
        add(k_otherId, 1, 1, texture.size(), 0);
        add(k_materialId, 2, a_version, a_definition.size(), number);
        if (a_hasBothTextures)
        {
            append(bytes, 0, 4);
        }
        append(bytes, 1, 4);
        bytes.insert(bytes.end(), texture.begin(), texture.end());
        bytes.insert(bytes.end(), texture.begin(), texture.end());
        append(bytes, a_definition);
        return bytes;
    };
    const auto complete = fixture.root.join("Surface.cuepak");
    const auto omitted = fixture.root.join("MissingMap.cuepak");
    const auto mismatch = fixture.root.join("MaterialVersion.cuepak");
    CHECK(complete.has_value() && omitted.has_value() && mismatch.has_value());
    CHECK(files.write_all(*complete.try_value(), makePack(definition, 3, true)).has_value());
    CHECK(files.write_all(*omitted.try_value(), makePack(definition, 3, false)).has_value());
    CHECK(files.write_all(*mismatch.try_value(), makePack(definition, 2, false)).has_value());
    const auto opened = cue::AssetPack::open(files, *complete.try_value());
    CHECK(opened.has_value());
    const auto id = cue::AssetId::parse(k_materialId, cue::AssetKind::Material);
    CHECK(id.has_value());
    const auto entry = opened.try_value()->lookup(*id.try_value());
    CHECK(entry.has_value() && (*entry.try_value())->formatVersion == 3 &&
          (*entry.try_value())->dependencies.size() == 2 &&
          (*entry.try_value())->dependencies[0].text() == k_textureId &&
          (*entry.try_value())->dependencies[1].text() == k_otherId);
    const auto decoded = opened.try_value()->read_material(k_materialId, {});
    CHECK(decoded.has_value() && decoded.try_value()->baseColorTexture == k_otherId &&
          decoded.try_value()->metallicRoughnessTexture == k_textureId);
    CHECK(cue::effective_material_alpha(*decoded.try_value()).mode == cue::MaterialAlphaMode::Opaque);
    const auto rejected = cue::AssetPack::open(files, *omitted.try_value());
    CHECK(!rejected.has_value() && rejected.try_error()->operation.starts_with("AssetPack.dependency_mismatch:"));
    const auto invalid = cue::AssetPack::open(files, *mismatch.try_value());
    CHECK(!invalid.has_value() && invalid.try_error()->operation == "AssetPack.material_version");
    auto allocator = cue::MemoryAllocator::create();
    CHECK(allocator.has_value());
    const auto lazy = cue::AssetPack::open_index_async(files, *omitted.try_value(), **allocator.try_value());
    CHECK(lazy.has_value());
    const auto incomplete = lazy.try_value()->read_material(k_materialId, {});
    CHECK(!incomplete.has_value() && incomplete.try_error()->operation.starts_with("AssetPack.dependency_mismatch:"));

    const auto alphaPath = fixture.root.join("Masked.cuepak");
    CHECK(alphaPath.has_value());
    definition[8] = '4';
    definition += "alphaMode=masked\nalphaCutoff=0.75\nalphaModeOverride=opaque\nalphaCutoffOverride=0.5\n";
    CHECK(files.write_all(*alphaPath.try_value(), makePack(definition, 4, true)).has_value());
    const auto alphaPack = cue::AssetPack::open_index_async(files, *alphaPath.try_value(), **allocator.try_value());
    CHECK(alphaPack.has_value());
    const auto alphaEntry = alphaPack.try_value()->lookup(*id.try_value());
    CHECK(alphaEntry.has_value() && (*alphaEntry.try_value())->formatVersion == 4 &&
          (*alphaEntry.try_value())->dependencies.size() == 2);
    const auto alphaMaterial = alphaPack.try_value()->read_material(k_materialId, {});
    CHECK(alphaMaterial.has_value() && alphaMaterial.try_value()->baseColorTexture == k_otherId &&
          alphaMaterial.try_value()->metallicRoughnessTexture == k_textureId);
    const auto &mask = *alphaMaterial.try_value();
    CHECK(mask.alpha.mode == cue::MaterialAlphaMode::Masked && mask.alpha.cutoff == 0.75f &&
          mask.alphaOverride.has_value() && cue::effective_material_alpha(mask).mode == cue::MaterialAlphaMode::Opaque);

    // v5 の 5 参照が 2 枚を共用するとき、索引と遅延読込が同じ ID を重複なく解決する
    auto layered = mask;
    layered.surface.normalTexture = k_textureId;
    layered.surface.occlusionTexture = k_textureId;
    layered.surface.emissiveTexture = k_otherId;
    layered.surface.layers = {{1.25f, 0.5f, 4.0f}, 2.0f, 0.75f, -0.5f, 0.25f, 0.2f, 0.5f};
    const auto layeredText = cue::serialize_material_asset(layered);
    CHECK(layeredText.starts_with("version=5\n"));
    const auto layerPath = fixture.root.join("Layered.cuepak");
    CHECK(layerPath.has_value() && files.write_all(*layerPath.try_value(), makePack(layeredText, 5, true)).has_value());
    auto loaded = cue::AssetPack::open_index_async(files, *layerPath.try_value(), **allocator.try_value());
    CHECK(loaded.has_value());
    const auto layerEntry = loaded.try_value()->lookup(*id.try_value());
    CHECK(layerEntry.has_value() && (*layerEntry.try_value())->dependencies.size() == 2);
    const auto layeredMaterial = loaded.try_value()->read_material(k_materialId, {});
    CHECK(layeredMaterial.has_value() && layeredMaterial.try_value()->surface == layered.surface &&
          layeredMaterial.try_value()->alphaOverride == mask.alphaOverride);
    CHECK(!cue::parse_material_asset(layeredText.substr(0, layeredText.find("sheen="))).has_value());
    CHECK(!cue::parse_material_asset(definition + "sheen=0.5\n").has_value());
    // v6 でも同一マップを複数用途に使ったときは、依存先と各パラメーターが往復する
    layered.surface.anisotropyTexture = k_textureId;
    layered.surface.coatNormalTexture = k_textureId;
    layered.surface.layers.anisotropyRotationDegrees = 90.0f;
    layered.surface.layers.coatNormalScale = 0.75f;
    layered.surface.layers.sheenColor = {0.2f, 0.8f, 1.0f};
    layered.surface.layers.sheenRoughness = 0.7f;
    const auto extended = cue::serialize_material_asset(layered);
    CHECK(extended.starts_with("version=6\n"));
    const auto parsed = cue::parse_material_asset(extended);
    CHECK(parsed.has_value() && parsed.try_value()->surface == layered.surface);
    const auto extendedPath = fixture.root.join("Coated.cuepak");
    CHECK(extendedPath.has_value() &&
          files.write_all(*extendedPath.try_value(), makePack(extended, 6, true)).has_value());
    auto packed = cue::AssetPack::open_index_async(files, *extendedPath.try_value(), **allocator.try_value());
    CHECK(packed.has_value());
    const auto coated = packed.try_value()->read_material(k_materialId, {});
    CHECK(coated.has_value() && coated.try_value()->surface == layered.surface);
    // v7 の Texture ノードでも既存の Map を共有し、起動読込と遅延読込で同じグラフを復元する
    auto graphMaterial = layered;
    graphMaterial.surface.graph.nodes.push_back({cue::MaterialOperation::Texture});
    graphMaterial.surface.graph.outputs[0] = 0;
    const auto graphPath = fixture.root.join("Graph.cuepak");
    const auto graphText = cue::serialize_material_asset(graphMaterial);
    CHECK(graphText.starts_with("version=7\n"));
    CHECK(graphPath.has_value() && files.write_all(*graphPath.try_value(), makePack(graphText, 7, true)).has_value());
    const auto graphPack = cue::AssetPack::open(files, *graphPath.try_value());
    CHECK(graphPack.has_value() && graphPack.try_value()->materials().size() == 1 &&
          graphPack.try_value()->materials().front().surface == graphMaterial.surface);
    auto graphIndex = cue::AssetPack::open_index_async(files, *graphPath.try_value(), **allocator.try_value());
    CHECK(graphIndex.has_value());
    const auto readGraph = graphIndex.try_value()->read_material(k_materialId, {});
    CHECK(readGraph.has_value() && readGraph.try_value()->surface == graphMaterial.surface);
    layered.surface.layers.sheenRoughness = 1.1f;
    CHECK(!cue::parse_material_asset(cue::serialize_material_asset(layered)).has_value());
    layered.surface.layers.sheenRoughness = 0.5f;
    layered.surface.layers.anisotropy = -1.01f;
    CHECK(!cue::parse_material_asset(cue::serialize_material_asset(layered)).has_value());
    layered.surface.layers.anisotropy = 0.0f;
    layered.surface.layers.emissive.z = std::numeric_limits<float>::infinity();
    CHECK(!cue::parse_material_asset(cue::serialize_material_asset(layered)).has_value());
    return 0;
}

/// @brief 新規 Material の作成・画像指定・解除が再読込後も残り、不正な参照で元の定義を失わない
int test_new_material()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    const auto &root = fixture.root;
    const auto path = root.join("New Material.cuemat");
    const auto duplicate = root.join("New Material(1).cuemat");
    const auto image = root.join("Color.png");
    const auto sky = root.join("Sky.dds");
    CHECK(path.has_value() && duplicate.has_value() && image.has_value() && sky.has_value());
    const auto &source = *path.try_value();
    const auto created = cue::create_material_asset(files, root, source, k_materialId);
    CHECK(created.has_value() && created.try_value()->assetId == k_materialId &&
          created.try_value()->baseColor == cue::MaterialAsset{}.baseColor && !created.try_value()->baseColorTexture);
    CHECK(!cue::create_material_asset(files, root, *duplicate.try_value(), k_materialId).has_value());
    CHECK(!cue::create_material_asset(files, root, source, k_otherId).has_value());
    CHECK(!cue::create_material_asset(files, root, *image.try_value(), k_otherId).has_value());

    CHECK(write(files, root, "Color.png", "color source fixture"));
    CHECK(cue::import_texture(files, root, *image.try_value(), k_textureId, cue::TextureColorSpace::Linear).has_value());
    CHECK(!cue::create_material_asset(files, root, *duplicate.try_value(), k_textureId).has_value());
    const auto apply = [&](const std::optional<std::string> &a_texture)
    {
        return cue::set_material_properties(files, root, source, created.try_value()->baseColor, {}, {}, nullptr,
                                            nullptr, &a_texture);
    };
    const std::optional<std::string> color{k_textureId};
    CHECK(!apply(color).has_value());
    CHECK(cue::set_texture_color_space(files, root, *image.try_value(), cue::TextureColorSpace::Srgb).has_value());
    CHECK(apply(color).has_value());

    // 実際の Cubemap と登録されていない ID は拒否し、直前の Base Color と Material ID を保つ
    cue::TextureData cube;
    cube.width = 1;
    cube.height = 1;
    cube.isCube = true;
    cube.bytes.resize(6 * 4);
    const auto dds = cue::encode_texture_dds(cube);
    CHECK(dds.has_value() && files.write_all(*sky.try_value(), *dds.try_value()).has_value());
    CHECK(cue::import_texture(files, root, *sky.try_value(), k_otherId).has_value());
    const auto invalid = apply(std::string(k_otherId));
    CHECK(!invalid.has_value() &&
          invalid.try_error()->operation.starts_with("AssetCatalog.baseColorTexture.requires_2d"));
    CHECK(!apply(std::string(k_modelId)).has_value());
    CHECK(!apply(std::string(k_materialId)).has_value());
    const auto reloaded = cue::AssetCatalog::load(files, root);
    CHECK(reloaded.has_value() && reloaded.try_value()->materials().size() == 1 &&
          reloaded.try_value()->materials().front().assetId == k_materialId &&
          reloaded.try_value()->materials().front().baseColorTexture == color);
    CHECK(apply(std::nullopt).has_value());
    const auto cleared = cue::AssetCatalog::load(files, root);
    CHECK(cleared.has_value() && cleared.try_value()->materials().size() == 1 &&
          cleared.try_value()->materials().front().assetId == k_materialId &&
          !cleared.try_value()->materials().front().baseColorTexture);

    // Editor を通さない手編集でも Cook 前の索引検証で同じ誤指定を止める
    CHECK(write(files, root, source.filename(), material(k_otherId)));
    const auto invalidCatalog = cue::AssetCatalog::load(files, root);
    CHECK(!invalidCatalog.has_value() &&
          invalidCatalog.try_error()->operation.starts_with("AssetCatalog.baseColorTexture.requires_2d"));
    return 0;
}

/// @brief 旧 Material の読み込みと、色・係数の一括保存および不正入力時の無変更を確認する
int test_material_properties()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    const auto &root = fixture.root;
    const auto path = root.join("Surface.cuemat");
    CHECK(path.has_value());
    const auto version1 = "version=1\nassetId=" + std::string(k_materialId) + "\ntype=Material\nbaseColor=1,1,1,1\n";
    const auto version2 = "version=2\n" + version1.substr(std::string_view("version=1\n").size());
    CHECK(!cue::parse_material_asset(version1 + "metallic=1\nroughness=1\n").has_value());
    CHECK(!cue::parse_material_asset(version2 + "metallic=1\n").has_value());
    CHECK(!cue::parse_material_asset(version2 + "metallic=1.01\nroughness=0.5\n").has_value());
    CHECK(!cue::parse_material_asset(version2 + "metallic=0.5\nroughness=nan\n").has_value());
    CHECK(!cue::parse_material_asset(version2 + "metallic=0.5\nroughness=0.5\nmetallic=0.5\n").has_value());
    const auto version4 = "version=4\n" + version1.substr(std::string_view("version=1\n").size());
    CHECK(!cue::parse_material_asset(version4 + "alphaMode=masked\n").has_value());
    CHECK(!cue::parse_material_asset(version4 + "alphaMode=masked\nalphaCutoff=-0.1\n").has_value());
    CHECK(!cue::parse_material_asset(version4 + "alphaMode=masked\nalphaCutoff=0.75\nalphaModeOverride=opaque\n")
               .has_value());
    auto baseline = cue::parse_material_asset(version1);
    CHECK(baseline.has_value() && !baseline.try_value()->metallicRoughness &&
          cue::effective_material_alpha(*baseline.try_value()) == cue::MaterialAlpha{} &&
          cue::serialize_material_asset(*baseline.try_value()) == version1);
    CHECK(write(files, root, "Surface.cuemat", version1));
    constexpr std::array color{0.25f, 0.5f, 0.75f, 1.0f};
    constexpr cue::MetallicRoughness surface{0.125f, 0.625f};
    CHECK(!cue::set_material_properties(files, root, *path.try_value(), color, cue::MetallicRoughness{2, 1})
               .has_value());
    const auto unchanged = files.read_all(*path.try_value());
    CHECK(unchanged.has_value() && std::ranges::equal(*unchanged.try_value(), std::as_bytes(std::span(version1))));
    CHECK(cue::set_material_properties(files, root, *path.try_value(), color, surface).has_value());
    const auto updated = cue::AssetCatalog::load(files, root);
    CHECK(updated.has_value() && updated.try_value()->materials().size() == 1);
    const auto &material = updated.try_value()->materials().front();
    CHECK(material.assetId == k_materialId && material.baseColor == color && material.metallicRoughness == surface);
    CHECK(cue::serialize_material_asset(material).starts_with("version=2\n"));
    const auto png = root.join("Surface.png");
    CHECK(png.has_value() && write(files, root, "Surface.png", "fixture"));
    CHECK(cue::import_texture(files, root, *png.try_value(), k_textureId).has_value());
    CHECK(!cue::set_material_properties(files, root, *path.try_value(), color, surface, std::string(k_textureId))
               .has_value());
    CHECK(cue::set_texture_color_space(files, root, *png.try_value(), cue::TextureColorSpace::Linear).has_value());
    CHECK(!cue::set_material_properties(files, root, *path.try_value(), color, std::nullopt, std::string(k_textureId))
               .has_value());
    const auto afterFailures = files.read_all(*path.try_value());
    const auto savedV2 = cue::serialize_material_asset(material);
    CHECK(afterFailures.has_value() &&
          std::ranges::equal(*afterFailures.try_value(), std::as_bytes(std::span(savedV2))));
    CHECK(cue::set_material_properties(files, root, *path.try_value(), color, surface, std::string(k_textureId))
              .has_value());
    const auto mapped = cue::AssetCatalog::load(files, root);
    CHECK(mapped.has_value());
    const auto &v3 = mapped.try_value()->materials().front();
    CHECK(cue::material_asset_format_version(v3) == 3 && v3.metallicRoughnessTexture == k_textureId);
    CHECK(!cue::set_texture_color_space(files, root, *png.try_value(), cue::TextureColorSpace::Srgb).has_value());
    auto v3Text = cue::serialize_material_asset(v3);
    CHECK(!cue::parse_material_asset(v3Text.substr(0, v3Text.find("metallicRoughnessTexture="))).has_value());
    v3Text[8] = '2';
    CHECK(!cue::parse_material_asset(v3Text).has_value());
    CHECK(cue::set_material_metallic_roughness(files, root, *path.try_value(), std::nullopt).has_value());
    const auto restored = cue::AssetCatalog::load(files, root);
    CHECK(restored.has_value() && !restored.try_value()->materials().front().metallicRoughness &&
          !restored.try_value()->materials().front().metallicRoughnessTexture &&
          restored.try_value()->materials().front().baseColor == color);

    // Inspector で Opaque へ手動変更し、解除時は元データの Mask 設定へ戻す
    CHECK(write(files, root, "Surface.cuemat", version4 + "alphaMode=masked\nalphaCutoff=1.25\n"));
    const std::optional<cue::MaterialAlpha> overrideAlpha{cue::MaterialAlpha{cue::MaterialAlphaMode::Opaque}};
    CHECK(cue::set_material_properties(files, root, *path.try_value(), color, std::nullopt, std::nullopt,
                                       &overrideAlpha).has_value());
    const auto overridden = cue::AssetCatalog::load(files, root);
    CHECK(overridden.has_value());
    const auto &overriddenMaterial = overridden.try_value()->materials().front();
    CHECK(overriddenMaterial.alpha.mode == cue::MaterialAlphaMode::Masked && overriddenMaterial.alpha.cutoff == 1.25f &&
          cue::effective_material_alpha(overriddenMaterial).mode == cue::MaterialAlphaMode::Opaque);
    const std::optional<cue::MaterialAlpha> resetAlpha;
    CHECK(cue::set_material_properties(files, root, *path.try_value(), color, std::nullopt, std::nullopt,
                                       &resetAlpha).has_value());
    const auto reset = cue::AssetCatalog::load(files, root);
    CHECK(reset.has_value());
    const auto &resetMaterial = reset.try_value()->materials().front();
    CHECK(!resetMaterial.alphaOverride &&
          cue::effective_material_alpha(resetMaterial) == cue::MaterialAlpha{cue::MaterialAlphaMode::Masked, 1.25f});

    // 色空間と係数の検証を先に行い、参照中の画像の用途変更も防ぐ
    cue::MaterialSurface layers;
    layers.normalTexture = k_textureId;
    layers.emissiveTexture = k_textureId;
    const auto saveSurface = [&]
    {
        return cue::set_material_properties(files, root, *path.try_value(), color, surface, {}, nullptr, &layers);
    };
    CHECK(!saveSurface().has_value());
    layers.emissiveTexture.reset();
    layers.layers.normalScale = 9.0f;
    CHECK(!saveSurface().has_value());
    layers.layers.normalScale = 2.0f;
    CHECK(saveSurface().has_value());
    CHECK(!cue::set_texture_color_space(files, root, *png.try_value(), cue::TextureColorSpace::Srgb).has_value());
    CHECK(cue::set_material_base_color(files, root, *path.try_value(), color).has_value());
    const auto v5Catalog = cue::AssetCatalog::load(files, root);
    CHECK(v5Catalog.has_value() && v5Catalog.try_value()->materials().front().surface == layers);
    // 既存表面をグラフ化した後、循環を含む変更を拒否して保存済みの値を維持する
    layers.graph.nodes.push_back({cue::MaterialOperation::Time});
    layers.graph.outputs[0] = 0;
    CHECK(saveSurface().has_value());
    const auto validGraph = layers.graph;
    layers.graph.nodes[0].op = cue::MaterialOperation::Abs;
    layers.graph.nodes[0].inputs[0] = 0;
    CHECK(!saveSurface().has_value());
    const auto v7Catalog = cue::AssetCatalog::load(files, root);
    CHECK(v7Catalog.has_value() && v7Catalog.try_value()->materials().front().surface.graph == validGraph);
    return 0;
}
/// @brief Effect の再生・合成設定、旧形式との互換性、Pack の ID・Texture 依存を確認する
int test_effect_asset()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    const auto &root = fixture.root;
    constexpr std::string_view k_effectId = "ff1ff632-a72a-40af-8d1c-7ec859d00bb1";
    const auto path = root.join("Spark.cuefx");
    const auto anotherPath = root.join("Other.cuefx");
    const auto packPath = root.join("Effect.cuepak");
    const auto wrongPack = root.join("MissingTexture.cuepak");
    const auto image = root.join("Spark.png");
    CHECK(path.has_value() && anotherPath.has_value() && packPath.has_value() && wrongPack.has_value() && image.has_value());
    CHECK(write(files, root, "Spark.png", "fixture"));
    CHECK(cue::import_texture(files, root, *image.try_value(), k_textureId).has_value());

    auto created = cue::create_effect_asset(files, root, *path.try_value(), k_effectId);
    CHECK(created.has_value() && created.try_value()->emitters == std::vector{cue::EffectEmitterDesc{}});
    CHECK(!cue::create_effect_asset(files, root, *anotherPath.try_value(), k_effectId).has_value());
    CHECK(!cue::create_effect_asset(files, root, *path.try_value(), k_otherId).has_value());
    auto updated = created.take_value();
    auto &emitter = updated.emitters.front();
    emitter = {48, 2.25f, 5.5f, 0.375f, {0.125f, 0.25f, 0.5f, 0.75f}, std::string(k_textureId)};
    const auto legacyText = cue::serialize_effect_asset(updated);
    CHECK(legacyText.starts_with("formatVersion=1\n"));
    const auto legacy = cue::parse_effect_asset(legacyText);
    CHECK(legacy.has_value() && legacy.try_value()->emitters == updated.emitters);
    CHECK(legacy.try_value()->emitters.front().blendMode == cue::EffectBlendMode::Additive);
    CHECK(!cue::parse_effect_asset(legacyText + "startDelay=0.5\n").has_value());

    emitter.playback = {0.75f, 1.5f, 8, true};
    CHECK(cue::save_effect_asset(files, root, updated).has_value());
    auto invalid = updated;
    invalid.emitters.front().count = cue::k_maxEffectParticleCount + 1;
    CHECK(!cue::save_effect_asset(files, root, invalid).has_value());
    invalid = updated;
    invalid.emitters.front().textureAssetId = k_otherId;
    CHECK(!cue::save_effect_asset(files, root, invalid).has_value());
    invalid = updated;
    invalid.emitters.front().playback.startDelay = std::numeric_limits<float>::quiet_NaN();
    CHECK(!cue::save_effect_asset(files, root, invalid).has_value());
    invalid = updated;
    invalid.emitters.front().playback.emissionDuration = 0.01f;
    CHECK(!cue::save_effect_asset(files, root, invalid).has_value());
    const auto catalog = cue::AssetCatalog::load(files, root);
    CHECK(catalog.has_value() && catalog.try_value()->effects().size() == 1);
    const auto effect = catalog.try_value()->effect(k_effectId);
    CHECK(effect.has_value() && (*effect.try_value())->emitters == updated.emitters);
    CHECK(!catalog.try_value()->effect(k_textureId).has_value());
    const auto definition = cue::serialize_effect_asset(updated);
    CHECK(definition.starts_with("formatVersion=2\n"));
    CHECK((*effect.try_value())->emitters.front().blendMode == cue::EffectBlendMode::Additive);
    CHECK(!cue::parse_effect_asset(definition + "speed=9\n").has_value());
    CHECK(!cue::parse_effect_asset(definition.substr(0, definition.find("loop=true\n"))).has_value());
    // 長時間再生の短縮で Loop の位相と寿命分の履歴を維持する
    const auto &playback = emitter.playback;
    CHECK(cue::effect_playback_end(playback, emitter.lifetime) == 2.25f);
    CHECK(cue::effect_playback_sample_age(playback, emitter.lifetime, 0.5) == 0.5f);
    CHECK(cue::effect_playback_sample_age(playback, emitter.lifetime, 2.5) == 2.5f);
    CHECK(cue::effect_playback_sample_age(playback, emitter.lifetime, 150'000'001.0) == 4.0f);
    auto finite = playback;
    finite.isLooping = false;
    CHECK(cue::effect_playback_end(finite, emitter.lifetime) == 4.5f);
    CHECK(cue::is_valid_effect_playback({0.75f, 0.0f, 0, false}));
    CHECK(!cue::is_valid_effect_playback({0.75f, 1.5f, 0, false}));
    CHECK(cue::is_valid_effect_playback({0.75f, cue::k_minEffectLoopPeriod, 0, true}));
    // 放出間隔で割り切れない Timeline 周期でも、長時間再生の折り返しで放出の位相を変えない
    constexpr cue::EffectPlayback fractionalLoop{0.0f, 0.75f, 2, true};
    CHECK(cue::effect_loop_sample_period(fractionalLoop) == 1.0);
    CHECK(cue::effect_playback_sample_age(fractionalLoop, 0.5f, 120.625) == 1.625f);
    auto selected = cue::AssetId::parse(k_effectId, cue::AssetKind::Effect);
    CHECK(selected.has_value() && catalog.try_value()->lookup(*selected.try_value()).has_value());

    // 参照順と索引順が異なり、同じ Texture を使う Emitter もある場合を確認する
    const auto flashImage = root.join("Flash.png");
    CHECK(flashImage.has_value() && write(files, root, "Flash.png", "flash fixture"));
    CHECK(cue::import_texture(files, root, *flashImage.try_value(), k_otherId).has_value());
    auto flash = emitter;
    flash.name = "閃光";
    flash.playback = {};
    flash.textureAssetId = k_otherId;
    auto sparks = emitter;
    sparks.name = "Sparks";
    sparks.playback = {0.15f, 0.0f, 0, false};
    auto embers = sparks;
    embers.name = "Embers";
    cue::EffectAsset multiple{std::string(k_effectId), *path.try_value(), {flash, sparks, embers}};
    const auto multipleText = cue::serialize_effect_asset(multiple);
    CHECK(multipleText.starts_with("formatVersion=3\n"));
    CHECK(multipleText.find("emitter.1.startDelay=0.15\n") != std::string::npos);
    CHECK(cue::effect_texture_asset_ids(multiple) == std::vector<std::string_view>{k_textureId, k_otherId});
    CHECK(cue::save_effect_asset(files, root, multiple).has_value());
    const auto restored = cue::AssetCatalog::load(files, root);
    CHECK(restored.has_value() && restored.try_value()->effects().front().emitters == multiple.emitters);
    CHECK(restored.try_value()->effects().front().emitters[1].blendMode == cue::EffectBlendMode::Additive);

    CHECK(!cue::parse_effect_asset(multipleText + "emitter.0.count=42\n").has_value());
    CHECK(!cue::parse_effect_asset(multipleText + "emitter.03.count=42\n").has_value());
    CHECK(!cue::parse_effect_asset(multipleText + "emitter.3.count=42\n").has_value());
    CHECK(!cue::parse_effect_asset(multipleText + "speed=2\n").has_value());
    CHECK(!cue::parse_effect_asset(multipleText + "emitter.0.blend=alpha\n").has_value());
    auto shaped = multiple;
    shaped.emitters.front().renderMode = cue::EffectRenderMode::Ribbon;
    shaped.emitters.front().motion = {0.25f, 0.5f, 0.125f};
    const auto shapedText = cue::serialize_effect_asset(shaped);
    CHECK(shapedText.starts_with("formatVersion=5\n"));
    const auto shapedResult = cue::parse_effect_asset(shapedText);
    CHECK(shapedResult.has_value() && shapedResult.try_value()->emitters == shaped.emitters);
    shaped.emitters.front().motion.drag = -1.0f;
    CHECK(!cue::validate_effect_asset(shaped).has_value());
    auto noName = multipleText;
    noName.erase(noName.find("emitter.1.name="), std::string_view("emitter.1.name=Sparks\n").size());
    CHECK(!cue::parse_effect_asset(noName).has_value());
    auto excessive = multiple;
    excessive.emitters.assign(5, flash);
    for (auto &entry : excessive.emitters)
    {
        entry.count = cue::k_maxEffectParticleCount;
    }
    CHECK(!cue::validate_effect_asset(excessive).has_value());
    excessive.emitters.clear();
    CHECK(!cue::validate_effect_asset(excessive).has_value());

    auto many = multiple;
    many.emitters.assign(cue::k_maxEffectEmittersPerAsset, flash);
    const auto manyText = cue::serialize_effect_asset(many);
    CHECK(manyText.size() > 4096 && manyText.size() <= cue::k_maxEffectAssetBytes);
    CHECK(cue::save_effect_asset(files, root, many).has_value());
    const auto restoredMany = cue::AssetCatalog::load(files, root);
    CHECK(restoredMany.has_value() && restoredMany.try_value()->effects().front().emitters == many.emitters);

    // 合成方式は Emitter ごとに保存する。Alpha を含む版ではすべての Emitter に指定が必要
    auto mixed = multiple;
    mixed.emitters[1].blendMode = cue::EffectBlendMode::Alpha;
    const auto mixedText = cue::serialize_effect_asset(mixed);
    constexpr std::string_view alpha = "emitter.1.blend=alpha\n";
    CHECK(mixedText.starts_with("formatVersion=4\n"));
    CHECK(mixedText.find("emitter.0.blend=additive\n") != std::string::npos);
    const auto alphaPosition = mixedText.find(alpha);
    CHECK(alphaPosition != std::string::npos);
    const auto parsedMixed = cue::parse_effect_asset(mixedText);
    CHECK(parsedMixed.has_value() && parsedMixed.try_value()->emitters == mixed.emitters);
    auto invalidBlend = mixedText;
    invalidBlend.replace(alphaPosition, alpha.size(), "emitter.1.blend=multiply\n");
    CHECK(!cue::parse_effect_asset(invalidBlend).has_value());
    invalidBlend = mixedText;
    invalidBlend.erase(alphaPosition, alpha.size());
    CHECK(!cue::parse_effect_asset(invalidBlend).has_value());
    CHECK(!cue::parse_effect_asset(mixedText + "emitter.1.blend=additive\n").has_value());
    CHECK(cue::save_effect_asset(files, root, mixed).has_value());
    const auto restoredMixed = cue::AssetCatalog::load(files, root);
    CHECK(restoredMixed.has_value() && restoredMixed.try_value()->effects().front().emitters == mixed.emitters);
    invalid = mixed;
    invalid.emitters[1].blendMode = static_cast<cue::EffectBlendMode>(2);
    CHECK(!cue::save_effect_asset(files, root, invalid).has_value());
    auto singleAlpha = updated;
    singleAlpha.emitters.front().blendMode = cue::EffectBlendMode::Alpha;
    const auto singleAlphaText = cue::serialize_effect_asset(singleAlpha);
    const auto parsedAlpha = cue::parse_effect_asset(singleAlphaText);
    CHECK(singleAlphaText.starts_with("formatVersion=4\n") && parsedAlpha.has_value() &&
          parsedAlpha.try_value()->emitters == singleAlpha.emitters);

    // v6 は親が後ろに並んでも ID で接続でき、モジュール順と全キーを維持する
    cue::EffectEmitterDesc group;
    group.name = "Root Group";
    group.node.id = 17;
    group.node.kind = cue::EffectNodeKind::Group;
    group.node.position = {0.5f, -0.2f, 2.0f};
    group.node.rotation = {0, 30.0f, 180.0f};
    group.node.scale = {0.7f, 1.2f, 0.9f};
    auto beam = flash;
    beam.node.id = 19;
    beam.node.parentId = group.node.id;
    beam.node.inheritRotation = false;
    beam.renderMode = cue::EffectRenderMode::Beam;
    beam.particles.beamLength = 5.25f;
    beam.particles.endTint = {0.5f, 1.0f, 0.1f};
    beam.particles.emissive = 2.0f;
    beam.particles.collidesWithFloor = true;
    cue::EffectModule curve;
    curve.source = cue::EffectSource::Curve;
    curve.keys = {{0, 0}, {0.35f, 1.4f}, {1, 0}};
    cue::EffectModule expression;
    expression.source = cue::EffectSource::Graph;
    expression.target = cue::EffectTarget::Emissive;
    expression.parameter = "強度,閾値";
    expression.graph = {{cue::EffectMath::Time}, {cue::EffectMath::Sine, 0}};
    beam.modules = {curve, expression};
    const auto library = root.join("Beam.cuefxmodule");
    CHECK(library.has_value());
    CHECK(!cue::save_effect_module_library(files, *library.try_value(), {}).has_value());
    CHECK(cue::save_effect_module_library(files, *library.try_value(), beam.modules).has_value());
    CHECK(!cue::save_effect_module_library(files, *library.try_value(), std::span(&curve, 1)).has_value());
    const auto storedModules = files.read_all(*library.try_value());
    const auto expectedModules = "cuefxmodule=1\n" + cue::serialize_effect_modules(beam.modules) + '\n';
    CHECK(storedModules.has_value() &&
          std::ranges::equal(*storedModules.try_value(), std::as_bytes(std::span(expectedModules))));
    cue::EffectEmitterDesc light;
    light.node.id = 20;
    light.node.parentId = group.node.id;
    light.node.kind = cue::EffectNodeKind::SpotLight;
    light.node.castsShadow = true;
    light.node.coneAngle = 14.5f;
    light.node.range = 3.4f;
    light.node.intensity = 123.5f;
    cue::EffectAsset tree{std::string(k_effectId), *path.try_value(), {beam, group, light, sparks}};
    std::array<cue::EffectEmitterDesc, 4> mixedIds{};
    mixedIds[1].node.id = 1;
    mixedIds[3].node.id = 3;
    CHECK(cue::effect_node_id(mixedIds, 0) == 2 && cue::effect_node_id(mixedIds, 1) == 1);
    CHECK(cue::effect_node_id(mixedIds, 2) == 4 && cue::effect_node_id(mixedIds, 3) == 3);
    CHECK(cue::effect_node_id(mixedIds, mixedIds.size()) == 0);
    const auto treeText = cue::serialize_effect_asset(tree);
    CHECK(treeText.starts_with("formatVersion=6\n"));
    CHECK(cue::save_effect_asset(files, root, tree).has_value());
    const auto restoredTree = cue::AssetCatalog::load(files, root);
    CHECK(restoredTree.has_value() && restoredTree.try_value()->effects().front().emitters == tree.emitters);
    auto wrongVersion = treeText;
    wrongVersion.replace(0, 15, "formatVersion=5");
    CHECK(!cue::parse_effect_asset(wrongVersion).has_value());
    CHECK(!cue::parse_effect_asset(treeText + "emitter.2.modules=-\n").has_value());
    auto wrongFields = treeText;
    const auto lightPart = wrongFields.find("emitter.2.light=");
    CHECK(lightPart != std::string::npos);
    wrongFields.insert(wrongFields.find('\n', lightPart), ",0");
    CHECK(!cue::parse_effect_asset(wrongFields).has_value());
    auto broken = tree;
    broken.emitters.front().node.parentId = 777;
    CHECK(!cue::validate_effect_asset(broken).has_value());
    broken = tree;
    broken.emitters[1].node.parentId = beam.node.id;
    CHECK(!cue::validate_effect_asset(broken).has_value());
    broken = tree;
    broken.emitters.front().node.id = light.node.id;
    CHECK(!cue::validate_effect_asset(broken).has_value());
    broken = tree;
    broken.emitters.front().modules[1].graph.back().left = 1;
    CHECK(!cue::validate_effect_asset(broken).has_value());
    broken = tree;
    broken.emitters.front().particles.beamLength = 0.0f;
    CHECK(!cue::validate_effect_asset(broken).has_value());
    auto maxed = tree;
    maxed.emitters.assign(4, flash);
    for (auto &entry : maxed.emitters)
    {
        entry.count = cue::k_maxEffectParticleCount;
    }
    maxed.emitters.push_back(group);
    maxed.emitters.push_back(light);
    CHECK(cue::validate_effect_asset(maxed).has_value());

    // 同じ子定義を複数回参照できる。逆向きの参照による循環が起きる変更は保存前に拒否する
    auto child = cue::create_effect_asset(files, root, *anotherPath.try_value(), k_materialId);
    CHECK(child.has_value());
    cue::EffectEmitterDesc nested;
    nested.node.kind = cue::EffectNodeKind::Effect;
    nested.node.id = 21;
    nested.node.assetId = k_materialId;
    auto parent = tree;
    parent.emitters.push_back(nested);
    nested.node.id = 22;
    parent.emitters.push_back(nested);
    CHECK(cue::save_effect_asset(files, root, parent).has_value());
    nested.node.assetId = k_effectId;
    child.try_value()->emitters = {nested};
    CHECK(!cue::save_effect_asset(files, root, *child.try_value()).has_value());
    const auto afterCycle = cue::AssetCatalog::load(files, root);
    CHECK(afterCycle.has_value() && afterCycle.try_value()->effects().size() == 2);

    // 索引が示す Texture は遅延読込できるため、Effect 本文の確認では DDS を展開しない
    constexpr std::array<std::byte, 152> texture{};
    const auto appendEntry = [](std::vector<std::byte> &a_bytes, std::string_view a_id, std::uint32_t a_kind,
                                std::uint64_t a_offset, std::size_t a_size, std::uint32_t a_start, std::uint32_t a_count)
    {
        append(a_bytes, a_id);
        append(a_bytes, a_kind, 4);
        append(a_bytes, a_offset, 8);
        append(a_bytes, a_size, 8);
        append(a_bytes, 1, 4);
        append(a_bytes, a_start, 4);
        append(a_bytes, a_count, 4);
        append(a_bytes, 0, 4);
    };
    const auto pack = [&](std::string_view a_text, std::span<const std::uint32_t> a_dependencies)
    {
        const auto dependencyCount = static_cast<std::uint32_t>(a_dependencies.size());
        const std::uint64_t firstPayload = 16 + 3 * 72 + dependencyCount * 4;
        std::vector<std::byte> bytes;
        append(bytes, "CUEPACK7");
        append(bytes, 3, 4);
        append(bytes, dependencyCount, 4);
        appendEntry(bytes, k_textureId, 1, firstPayload, texture.size(), 0, 0);
        appendEntry(bytes, k_otherId, 1, firstPayload + texture.size(), texture.size(), 0, 0);
        appendEntry(bytes, k_effectId, 9, firstPayload + 2 * texture.size(), a_text.size(), 0, dependencyCount);
        for (const auto dependency : a_dependencies)
        {
            append(bytes, dependency, 4);
        }
        bytes.insert(bytes.end(), texture.begin(), texture.end());
        bytes.insert(bytes.end(), texture.begin(), texture.end());
        append(bytes, a_text);
        return bytes;
    };
    constexpr std::array<std::uint32_t, 2> dependencies{0, 1};
    constexpr std::array<std::uint32_t, 1> firstTexture{0};
    CHECK(files.write_all(*packPath.try_value(), pack(mixedText, dependencies)).has_value());
    CHECK(files.write_all(*wrongPack.try_value(), pack(mixedText, firstTexture)).has_value());
    const auto opened = cue::AssetPack::open(files, *packPath.try_value());
    CHECK(opened.has_value());
    const auto packed = opened.try_value()->read_effect(*selected.try_value());
    CHECK(packed.has_value() && packed.try_value()->emitters == mixed.emitters &&
          packed.try_value()->source.is_empty());
    const auto missing = cue::AssetPack::open(files, *wrongPack.try_value());
    CHECK(missing.has_value());
    const auto incomplete = missing.try_value()->read_effect(*selected.try_value());
    CHECK(!incomplete.has_value() && incomplete.try_error()->operation.starts_with("AssetPack.dependency_mismatch:"));
    const auto legacyPack = root.join("LegacyEffect.cuepak");
    CHECK(legacyPack.has_value() && files.write_all(*legacyPack.try_value(), pack(definition, firstTexture)).has_value());
    const auto openedLegacy = cue::AssetPack::open(files, *legacyPack.try_value());
    CHECK(openedLegacy.has_value());
    const auto packedLegacy = openedLegacy.try_value()->read_effect(*selected.try_value());
    CHECK(packedLegacy.has_value() && packedLegacy.try_value()->emitters == updated.emitters);
    const auto treePack = root.join("Tree.cuepak");
    CHECK(treePack.has_value() && files.write_all(*treePack.try_value(), pack(treeText, dependencies)).has_value());
    const auto openedTree = cue::AssetPack::open(files, *treePack.try_value());
    CHECK(openedTree.has_value());
    const auto packedTree = openedTree.try_value()->read_effect(*selected.try_value());
    CHECK(packedTree.has_value() && packedTree.try_value()->emitters == tree.emitters);
    const auto circularPack = root.join("Circular.cuepak");
    constexpr std::array<std::uint32_t, 1> self{2};
    CHECK(circularPack.has_value() && files.write_all(*circularPack.try_value(), pack(treeText, self)).has_value());
    CHECK(!cue::AssetPack::open(files, *circularPack.try_value()).has_value());

    // 同じ子 Effect を 2 回配置しても依存は 1 件とし、子だけが持つ音声とモジュールを復元する
    cue::EffectEmitterDesc sound;
    sound.node.id = 23;
    sound.node.parentId = group.node.id;
    sound.node.kind = cue::EffectNodeKind::Audio;
    sound.node.assetId = k_audioId;
    beam.textureAssetId.reset();
    child.try_value()->emitters = {group, beam, sound};
    nested.node.assetId = k_materialId;
    parent.emitters = {nested};
    nested.node.id = 24;
    parent.emitters.push_back(nested);
    const auto childText = cue::serialize_effect_asset(*child.try_value());
    const auto parentText = cue::serialize_effect_asset(parent);
    std::vector<std::byte> nestedBytes;
    append(nestedBytes, "CUEPACK7");
    append(nestedBytes, 3, 4);
    append(nestedBytes, 2, 4);
    constexpr std::uint64_t audioOffset = 16 + 3 * 72 + 2 * 4;
    constexpr std::uint64_t audioSize = 24 + 27;
    appendEntry(nestedBytes, k_audioId, 8, audioOffset, audioSize, 0, 0);
    appendEntry(nestedBytes, k_materialId, 9, audioOffset + audioSize, childText.size(), 0, 1);
    appendEntry(nestedBytes, k_effectId, 9, audioOffset + audioSize + childText.size(), parentText.size(), 1, 1);
    append(nestedBytes, 0, 4);
    append(nestedBytes, 1, 4);
    append(nestedBytes, 2, 4);
    append(nestedBytes, 0, 4);
    append(nestedBytes, 0, 8);
    append(nestedBytes, 0, 8);
    append(nestedBytes, "OggS");
    nestedBytes.resize(audioOffset + audioSize);
    append(nestedBytes, childText);
    append(nestedBytes, parentText);
    const auto nestedPath = root.join("Nested.cuepak");
    CHECK(nestedPath.has_value() && files.write_all(*nestedPath.try_value(), nestedBytes).has_value());
    const auto nestedPack = cue::AssetPack::open(files, *nestedPath.try_value());
    const auto childId = cue::AssetId::parse(k_materialId, cue::AssetKind::Effect);
    const auto audioId = cue::AssetId::parse(k_audioId, cue::AssetKind::Audio);
    CHECK(nestedPack.has_value() && childId.has_value() && audioId.has_value());
    const auto packedParent = nestedPack.try_value()->read_effect(*selected.try_value());
    const auto packedChild = nestedPack.try_value()->read_effect(*childId.try_value());
    const auto packedAudio = nestedPack.try_value()->read_audio(*audioId.try_value());
    CHECK(packedParent.has_value() && packedParent.try_value()->emitters == parent.emitters);
    CHECK(packedChild.has_value() && packedChild.try_value()->emitters == child.try_value()->emitters);
    CHECK(packedAudio.has_value() && packedAudio.try_value()->encoding == cue::AudioEncoding::OggVorbis);

    // Effect だけが使う Model と上書き Material の間で同じ Texture を共有する
    auto meshEffect = updated;
    auto &modelEmitter = meshEffect.emitters.front();
    modelEmitter.renderMode = cue::EffectRenderMode::Mesh;
    modelEmitter.modelAssetId = k_modelId;
    modelEmitter.materialAssetId = k_materialId;
    const auto meshText = cue::serialize_effect_asset(meshEffect);
    CHECK(meshText.starts_with("formatVersion=7\n"));
    const auto cubeMesh = cue::create_cube_mesh();
    CHECK(cubeMesh.has_value());
    const auto modelBytes = cue::encode_model_asset(k_modelId, k_materialId, *cubeMesh.try_value());
    CHECK(modelBytes.has_value());
    const auto surfaceText = material(k_textureId);
    const auto meshPackPath = root.join("MeshEffect.cuepak");
    CHECK(meshPackPath.has_value());
    std::vector<std::byte> meshBytes;
    append(meshBytes, "CUEPACK7");
    append(meshBytes, 4, 4);
    append(meshBytes, 5, 4);
    constexpr auto imageOffset = 16 + 4 * 72 + 5 * 4;
    constexpr auto surfaceOffset = imageOffset + texture.size();
    const auto modelOffset = surfaceOffset + surfaceText.size();
    appendEntry(meshBytes, k_textureId, 1, imageOffset, texture.size(), 0, 0);
    appendEntry(meshBytes, k_materialId, 2, surfaceOffset, surfaceText.size(), 0, 1);
    appendEntry(meshBytes, k_modelId, 3, modelOffset, modelBytes.try_value()->size(), 1, 1);
    appendEntry(meshBytes, k_effectId, 9, modelOffset + modelBytes.try_value()->size(), meshText.size(), 2, 3);
    for (const auto dependency : {0u, 1u, 0u, 1u, 2u})
    {
        append(meshBytes, dependency, 4);
    }
    meshBytes.insert(meshBytes.end(), texture.begin(), texture.end());
    append(meshBytes, surfaceText);
    meshBytes.insert(meshBytes.end(), modelBytes.try_value()->begin(), modelBytes.try_value()->end());
    append(meshBytes, meshText);
    CHECK(files.write_all(*meshPackPath.try_value(), meshBytes).has_value());
    const auto meshPack = cue::AssetPack::open(files, *meshPackPath.try_value());
    CHECK(meshPack.has_value());
    const auto packedMesh = meshPack.try_value()->read_effect(*selected.try_value());
    CHECK(packedMesh.has_value() && packedMesh.try_value()->emitters == meshEffect.emitters);
    return 0;
}
} // namespace

/// @brief 再 Import、移動・改名、重複・欠落・型不一致を実 FileSystem と同じ手順で確認する
int main()
{
    if (const int result = test_effect_asset(); result != 0)
    {
        return result;
    }
    if (const int result = test_audio_clips(); result != 0)
    {
        return result;
    }
    if (const int result = test_new_material(); result != 0)
    {
        return result;
    }
    if (const int result = test_material_properties(); result != 0)
    {
        return result;
    }
    if (const int result = test_material_map_pack(); result != 0)
    {
        return result;
    }
    if (const int result = test_async_read_failures(); result != 0)
        return result;
    if (const int result = test_scene_buffers(); result != 0)
        return result;
    if (const int result = test_texture_buffers(); result != 0)
        return result;
    if (const int result = test_model_asset(); result != 0)
        return result;
    if (const int result = test_skinned_mesh_asset(); result != 0)
        return result;
    if (const int result = test_multi_mesh_asset(); result != 0)
        return result;
    if (const int result = test_shader_pack(); result != 0)
        return result;

    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    auto content = fixture.root.join("Content");
    CHECK(content.has_value());
    const auto &root = *content.try_value();
    auto empty = cue::AssetCatalog::load(files, root);
    CHECK(empty.has_value() && empty.try_value()->textures().empty() && empty.try_value()->materials().empty());

    // Catalog は PNG の配置と型を検証する。デコードは Cook 側の責務
    CHECK(write(files, root, "Textures/UV.png", "source fixture"));
    auto source = root.join("Textures/UV.png");
    auto sidecar = root.join("Textures/UV.png.cuemeta");
    CHECK(source.has_value() && sidecar.has_value());
    auto imported = cue::import_texture(files, root, *source.try_value(), k_textureId);
    CHECK(imported.has_value() && imported.try_value()->assetId == k_textureId &&
          !imported.try_value()->isPackageRequested);
    auto repeated = cue::import_texture(files, root, *source.try_value(), k_otherId, cue::TextureColorSpace::Linear);
    CHECK(repeated.has_value() && repeated.try_value()->assetId == k_textureId &&
          repeated.try_value()->colorSpace == cue::TextureColorSpace::Srgb);
    const auto metadata = "version=1\nassetId=" + std::string(k_textureId) +
                          "\ntype=Texture\ncolorSpace=sRGB\nincludeInPackage=";
    CHECK(write(files, root, "Textures/UV.png.cuemeta", metadata + "yes\n"));
    const auto invalidPackageFlag = cue::AssetCatalog::load(files, root);
    CHECK(!invalidPackageFlag.has_value() && invalidPackageFlag.try_error()->operation == "AssetCatalog.texture_fields");
    CHECK(write(files, root, "Textures/UV.png.cuemeta", metadata + "false\n"));
    const auto excluded = cue::AssetCatalog::load(files, root);
    CHECK(excluded.has_value() && !excluded.try_value()->textures().front().isPackageRequested);
    CHECK(write(files, root, "Textures/UV.png.cuemeta", metadata + "true\n"));
    auto reread = cue::import_texture(files, root, *source.try_value(), k_otherId);
    CHECK(reread.has_value() && reread.try_value()->assetId == k_textureId && reread.try_value()->isPackageRequested);
    CHECK(cue::set_texture_color_space(files, root, *source.try_value(), cue::TextureColorSpace::Linear).has_value());
    const auto linear = cue::AssetCatalog::load(files, root);
    CHECK(linear.has_value() && linear.try_value()->textures().front().assetId == k_textureId &&
          linear.try_value()->textures().front().colorSpace == cue::TextureColorSpace::Linear &&
          linear.try_value()->textures().front().isPackageRequested);
    CHECK(cue::set_texture_color_space(files, root, *source.try_value(), cue::TextureColorSpace::Srgb).has_value());
    CHECK(write(files, root, "Materials/Test.cuemat", material(k_textureId)));
    const auto mismatch = cue::set_texture_color_space(files, root, *source.try_value(), cue::TextureColorSpace::Linear);
    CHECK(!mismatch.has_value() && mismatch.try_error()->operation.find("Test.cuemat [baseColorTexture]") != std::string::npos);

    auto loaded = cue::AssetCatalog::load(files, root);
    CHECK(loaded.has_value() && loaded.try_value()->textures().size() == 1 && loaded.try_value()->materials().size() == 1);
    auto selected = loaded.try_value()->material(k_materialId);
    CHECK(selected.has_value() && (*selected.try_value())->baseColor[0] == 0.5f &&
          (*selected.try_value())->baseColorTexture == k_textureId);
    auto wrongType = loaded.try_value()->texture(k_materialId);
    CHECK(!wrongType.has_value() && wrongType.try_error()->operation == "AssetCatalog.type_mismatch");

    auto relocated = root.join("Renamed");
    auto newSource = root.join("Renamed/チェッカー.PNG");
    auto newSidecar = root.join("Renamed/チェッカー.PNG.cuemeta");
    CHECK(relocated.has_value() && newSource.has_value() && newSidecar.has_value());
    CHECK(files.create_directories(*relocated.try_value()).has_value());
    CHECK(files.rename(*source.try_value(), *newSource.try_value()).has_value());
    CHECK(files.rename(*sidecar.try_value(), *newSidecar.try_value()).has_value());
    auto moved = cue::AssetCatalog::load(files, root);
    CHECK(moved.has_value());
    auto texture = moved.try_value()->texture(k_textureId);
    CHECK(texture.has_value() && (*texture.try_value())->source.utf8() == newSource.try_value()->utf8() &&
          (*texture.try_value())->isPackageRequested);
    auto typedTexture = cue::AssetId::parse(k_textureId, cue::AssetKind::Texture);
    CHECK(typedTexture.has_value() && moved.try_value()->lookup(*typedTexture.try_value()).has_value());

    CHECK(write(files, root, "Materials/Test.cuemat", material(k_otherId)));
    auto missingReference = cue::AssetCatalog::load(files, root);
    CHECK(!missingReference.has_value() &&
          missingReference.try_error()->operation.starts_with("AssetCatalog.missing_texture:") &&
          missingReference.try_error()->operation.find("Test.cuemat [baseColorTexture]") != std::string::npos);
    CHECK(write(files, root, "Materials/Test.cuemat", material(k_materialId)));
    auto invalidReference = cue::AssetCatalog::load(files, root);
    CHECK(!invalidReference.has_value() && invalidReference.try_error()->operation.starts_with("AssetCatalog.type_mismatch:"));
    CHECK(write(files, root, "Materials/Test.cuemat", material(k_textureId)));

    CHECK(write(files, root, "Other.png", "other source fixture"));
    auto other = root.join("Other.png");
    CHECK(other.has_value());
    auto duplicateImport = cue::import_texture(files, root, *other.try_value(), k_textureId);
    CHECK(!duplicateImport.has_value() && duplicateImport.try_error()->operation == "AssetCatalog.duplicate_id");
    CHECK(cue::import_texture(files, root, *other.try_value(), k_otherId).has_value());
    CHECK(write(files, root, "Other.png.cuemeta", "version=1\nassetId=" + std::string(k_textureId) +
                                                   "\ntype=Texture\ncolorSpace=Linear\n"));
    auto duplicate = cue::AssetCatalog::load(files, root);
    CHECK(!duplicate.has_value() && duplicate.try_error()->operation == "AssetCatalog.duplicate_id");
    CHECK(files.remove(*newSource.try_value()).has_value());
    auto orphan = cue::AssetCatalog::load(files, root);
    CHECK(!orphan.has_value() && orphan.try_error()->operation.starts_with("AssetCatalog.texture_source_missing:"));
    return 0;
}
