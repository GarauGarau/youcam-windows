#include "recorder.h"
#include "visuals.h"
#include "audio_mix.h"
#include <codecapi.h>
#include <dxgi.h>
#include <cstring>
#include <optional>

namespace youcam {
namespace {
bool avoidHardwareH264() {
    // This AMD driver faults inside amdh264enc64.dll on its own worker thread.
    // An HRESULT fallback cannot catch it. Keep acceleration on other versions.
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(index, &adapter))) return false;
        DXGI_ADAPTER_DESC1 info{};
        LARGE_INTEGER version{};
        if (SUCCEEDED(adapter->GetDesc1(&info)) && info.VendorId == 0x1002 &&
            SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version)) &&
            version.HighPart == (32 << 16) && version.LowPart == MAKELONG(19001, 22024))
            return true;
    }
}
ComPtr<IMFMediaType> videoType(REFGUID subtype, uint32_t width, uint32_t height) {
    ComPtr<IMFMediaType> type;
    check(MFCreateMediaType(&type), "Create video format");
    check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "Set video type");
    check(type->SetGUID(MF_MT_SUBTYPE, subtype), "Set video codec");
    check(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, width, height), "Set full video resolution");
    check(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, 30, 1), "Set video rate");
    MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    return type;
}
} // namespace

// Changes are indexed on the same 30 Hz grid as the MP4. Keep at most one
// value per tick. Each source keeps its own clock (a webcam can arrive much
// later than a screen update captured at the very same instant).
template <typename T> class VideoChanges {
    std::deque<std::pair<int64_t, T>> changes_;
  public:
    void put(int64_t tick, const T &value) {
        if (changes_.empty()) {
            changes_.emplace_back(0, value);
        } else if (changes_.back().second != value) {
            if (tick == changes_.back().first) changes_.back().second = value;
            else if (tick > changes_.back().first) changes_.emplace_back(tick, value);
        }
    }
    T at(int64_t tick) {
        while (changes_.size() > 1 && changes_[1].first <= tick) changes_.pop_front();
        return changes_.empty() ? T{} : changes_.front().second;
    }
    int64_t next() const { return changes_.size() > 1 ? changes_[1].first : INT64_MAX; }
    int64_t releaseBefore(size_t limit) const {
        return changes_.size() > limit ? changes_[changes_.size() - limit].first : 0;
    }
};

class RecordingVideo {
    using Picture = std::shared_ptr<const Frame>;
    VideoChanges<Picture> primary_, cameras_;
    VideoChanges<CameraOverlay> overlays_;
    Picture previousPrimary_, previousCamera_;
    CameraOverlay previousOverlay_;
    const Source &source_;
    uint32_t width_, height_;
    int turns_;
    bool primaryIsCamera_;
    int64_t lastCameraTime_ = 0;

    CameraFrameClock cameraClock_;

  public:
    uint64_t cameraFrames = 0;
    RecordingVideo(const Source &source, uint32_t width, uint32_t height, int turns, bool primaryIsCamera)
        : source_(source), width_(width), height_(height), turns_(turns), primaryIsCamera_(primaryIsCamera) {}

    void receive(Movie &movie, const Picture &frame, const Picture &webcam, const CameraOverlay &overlay,
                 const Timeline &timeline, int64_t elapsed) {
        auto captureTick = [&](const Picture &image, bool camera) -> std::optional<int64_t> {
            if (!image) return {};
            auto qpc = image->capturedAt;
            std::optional<int64_t> tick;
            if (qpc) timeline.during(qpc, qpc + 1, [&](const Timeline::Segment &s) {
                tick = camera ? cameraClock_.tick(s.time(qpc)) : nearestVideoTick(s.time(qpc));
            });
            // A static desktop is still the starting image when capture resumes.
            if (!tick && !timeline.paused() && (!qpc || !camera))
                tick = nearestVideoTick(qpc ? timeline.time(qpc) : elapsed);
            return tick;
        };
        const auto primaryTick = captureTick(frame, primaryIsCamera_);
        const auto webcamTick = captureTick(webcam, true);
        if (primaryTick) primary_.put(*primaryTick, frame);
        if (webcamTick) cameras_.put(*webcamTick, webcam);
        if (!timeline.paused()) overlays_.put(nearestVideoTick(elapsed), overlay);

        // Commit through the latest camera capture, allowing in-flight frames
        // and intervening desktop updates to land at their capture time. A
        // stationary source must still feed the encoder during the recording.
        const auto ready = std::max((overlay.enabled ? webcamTick : primaryTick).value_or(0),
                                    nearestVideoTick(elapsed - Timeline::deliveryWindow));
        // Bound desktop history even at 8K with a delayed webcam.
        const size_t limit = std::clamp<size_t>((96u << 20) / frame->bgra.size(), 2, 10);
        encode(movie, std::min(nearestVideoTick(elapsed), std::max(ready, primary_.releaseBefore(limit))));
    }
    void finish(Movie &movie, int64_t elapsed) {
        // Include the frame containing Stop so the WAV and AAC keep the last
        // captured syllable even if it ends in the first half of a video frame.
        encode(movie, std::max<int64_t>(1, (elapsed * 30 + 9999999) / 10000000));
    }

  private:
    void encode(Movie &movie, int64_t end) {
        while (movie.videoFrames_ < end) {
            auto pos = movie.videoFrames_;
            auto base = primary_.at(pos);
            if (!base) return;
            auto overlay = overlays_.at(pos);
            auto camera = cameras_.at(pos);
            if (!overlay.enabled) camera.reset();
            auto next = std::min({end, primary_.next(), overlays_.next(), cameras_.next()});
            const bool changed = base != previousPrimary_ || camera != previousCamera_ || overlay != previousOverlay_;
            const Frame *pixels = base.get();
            Frame transformed;
            if (changed) {
                if (camera) {
                    transformed = composeWindow(*base, *camera, overlay);
                    pixels = &transformed;
                } else if (turns_) {
                    transformed = rotateFrame(*base, turns_);
                    pixels = &transformed;
                }
                if (cameraSource(source_.kind) && !source_.crop.full()) {
                    transformed = cropFrame(*pixels, source_.crop);
                    pixels = &transformed;
                }
                if (pixels->width != width_ || pixels->height != height_ || source_.mirror) {
                    transformed = fitFrame(*pixels, width_, height_, source_.mirror);
                    pixels = &transformed;
                }
            }
            movie.writeVideoUntil(next, changed ? pixels : nullptr);
            const auto cameraTime = camera ? camera->capturedAt : primaryIsCamera_ ? base->capturedAt : 0;
            if (cameraTime && cameraTime != lastCameraTime_) ++cameraFrames;
            lastCameraTime_ = cameraTime;
            previousPrimary_ = std::move(base);
            previousCamera_ = std::move(camera);
            previousOverlay_ = overlay;
        }
    }
};
void Movie::open(IMFByteStream *file, uint32_t width, uint32_t height, bool audio,
                 bool hardware, bool hevc) {
    ComPtr<IMFAttributes> attributes;
    check(MFCreateAttributes(&attributes, 4), "Create encoder attributes");
    attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
    attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hardware);
    attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    check(MFCreateSinkWriterFromURL(nullptr, file, attributes.Get(), &writer_),
          "Create MP4 recording");
    auto output = videoType(hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264, width, height);
    UINT32 bitrate = UINT32(std::clamp<uint64_t>(uint64_t(width) * height * 30 / 4, 2000000, 400000000));
    output->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
    if (!hevc)
        output->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    check(writer_->AddStream(output.Get(), &video_), "Configure native-resolution video encoder");
    auto input = videoType(MFVideoFormat_NV12, width, height);
    input->SetUINT32(MF_MT_DEFAULT_STRIDE, width);
    check(writer_->SetInputMediaType(video_, input.Get(), nullptr), "Connect full-resolution video input");
    if (audio) {
        ComPtr<IMFMediaType> compressed;
        check(MFCreateMediaType(&compressed), "Create AAC type");
        compressed->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        compressed->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        compressed->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, std::min<uint32_t>(2, audioFormat_.channels));
        compressed->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, audioFormat_.rate == 44100 ? 44100 : 48000);
        compressed->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        compressed->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);
        compressed->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 1);
        compressed->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        compressed->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
        check(writer_->AddStream(compressed.Get(), &audio_), "Configure AAC encoder");
        ComPtr<IMFMediaType> pcm;
        check(MFCreateMediaType(&pcm), "Create audio format");
        pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        pcm->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, audioFormat_.channels);
        pcm->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, audioFormat_.rate);
        pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
        pcm->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, audioFormat_.channels * 4);
        pcm->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, audioFormat_.rate * audioFormat_.channels * 4);
        pcm->SetUINT32(MF_MT_AUDIO_CHANNEL_MASK, audioFormat_.channelMask);
        check(writer_->SetInputMediaType(audio_, pcm.Get(), nullptr), "Connect microphone encoder");
    }
    check(writer_->BeginWriting(), "Start native video encoder");
    codec = hevc ? L"HEVC" : hardware ? L"H.264" : L"H.264 (software)";
    width_ = width;
    height_ = height;
    videoFrames_ = 0;
}
void Movie::start(const std::filesystem::path &path, uint32_t width, uint32_t height, bool audio, AudioFormat format) {
    audioFormat_ = format;
    videoPath_.clear();
    masterPath_.clear();
    if (audio) {
        // The WAV and AAC encoder consume the same aligned PCM, including any
        // startup silence, clock corrections and padding to the last video frame.
        master_.open(wavePath(path), format, [this, format](std::span<const float> pcm, uint64_t first) {
            auto time = int64_t(first * 10000000 / format.rate);
            auto end = int64_t((first + pcm.size() / format.channels) * 10000000 / format.rate);
            sample(audio_, pcm.data(), pcm.size_bytes(), time, end - time);
        });
        masterPath_ = wavePath(path);
    }
    std::string error;
    // Preserve dimensions for every attempt. Allow Windows to select a GPU MFT,
    // then try its software H.264 encoder; HEVC can support larger GPU modes.
    const bool skipHardwareH264 = avoidHardwareH264();
    for (auto [hardware, hevc] : {std::pair{true, false}, std::pair{false, false}, std::pair{true, true}}) {
        if (hardware && !hevc && skipHardwareH264) continue;
        ComPtr<IMFByteStream> file;
        auto hr = MFCreateFile(MF_ACCESSMODE_READWRITE, MF_OPENMODE_FAIL_IF_EXIST, MF_FILEFLAGS_NONE,
                               path.c_str(), &file);
        if (FAILED(hr)) {
            discardEmptyFiles();
            check(hr, "Create a new MP4 file");
        }
        videoPath_ = path;
        try {
            open(file.Get(), width, height, audio, hardware, hevc);
            return;
        } catch (const std::exception &failed) {
            error = failed.what();
            writer_.Reset();
            file.Reset();
            std::error_code ignored;
            std::filesystem::remove(videoPath_, ignored);
            videoPath_.clear();
        }
    }
    discardEmptyFiles();
    throw std::runtime_error("No installed Windows encoder accepted " + narrow(dimensions(width, height)) +
                             ". Resolution was not reduced. " + error);
}
void Movie::sample(DWORD stream, const void *data, size_t bytes, int64_t time, int64_t duration) {
    if (bytes > MAXDWORD)
        throw std::runtime_error("Frame exceeds Media Foundation's buffer size.");
    ComPtr<IMFMediaBuffer> buffer;
    check(MFCreateMemoryBuffer(DWORD(bytes), &buffer), "Allocate encoder buffer");
    BYTE *destination = nullptr;
    check(buffer->Lock(&destination, nullptr, nullptr), "Lock encoder buffer");
    std::memcpy(destination, data, bytes);
    check(buffer->Unlock(), "Unlock encoder buffer");
    check(buffer->SetCurrentLength(DWORD(bytes)), "Set encoder buffer length");
    ComPtr<IMFSample> sample;
    check(MFCreateSample(&sample), "Create encoder sample");
    check(sample->AddBuffer(buffer.Get()), "Attach encoder buffer");
    check(sample->SetSampleTime(time), "Set sample timestamp");
    check(sample->SetSampleDuration(duration), "Set sample duration");
    check(writer_->WriteSample(stream, sample.Get()), "Encode recording sample");
}
void Movie::video(const Frame &frame, int64_t timestamp, int64_t duration) {
    if (timestamp < 0 || duration <= 0)
        throw std::runtime_error("Invalid video interval.");
    // A nominal MF_MT_FRAME_RATE does not convert variable-duration samples.
    // Keep the capture clock, rounding each transition to the nearest frame;
    // duplicate images when capture is slow instead of stretching one sample.
    const auto endFrame = std::max<int64_t>(1, nearestVideoTick(timestamp + duration));
    writeVideoUntil(endFrame, &frame);
}
void Movie::writeVideoUntil(int64_t endFrame, const Frame *changed) {
    if (endFrame <= videoFrames_)
        return;
    if (changed) {
        if (changed->width != width_ || changed->height != height_)
            throw std::runtime_error("Video resolution changed unexpectedly.");
        toNV12(*changed, videoBuffer_);
    }
    while (videoFrames_ < endFrame) {
        // Use rational endpoints, not accumulated 333333-tick durations. Round
        // up to 100 ns so MP4 timescale conversion does not put frames early.
        const auto time = (videoFrames_ * 10000000 + 29) / 30;
        const auto next = ((videoFrames_ + 1) * 10000000 + 29) / 30;
        sample(video_, videoBuffer_.data(), videoBuffer_.size(), time, next - time);
        ++videoFrames_;
    }
}
void Movie::finish() {
    std::exception_ptr waveError;
    try { master_.finish(videoFrames_ ? (videoFrames_ * 10000000 + 29) / 30 : -1); }
    catch (...) { waveError = std::current_exception(); }
    if (writer_) {
        HRESULT hr = writer_->Finalize();
        writer_.Reset();
        check(hr, "Finalize MP4 recording");
    }
    if (waveError) std::rethrow_exception(waveError);
}
void Movie::discardEmptyFiles() {
    std::error_code ignored;
    if (!videoPath_.empty()) {
        std::filesystem::remove(videoPath_, ignored);
        videoPath_.clear();
    }
    if (!masterPath_.empty()) {
        master_.finish();
        std::filesystem::remove(masterPath_, ignored);
        masterPath_.clear();
    }
}
std::filesystem::path nextMoviePath() {
    PWSTR desktop = nullptr;
    check(SHGetKnownFolderPath(FOLDERID_Desktop, KF_FLAG_CREATE, nullptr, &desktop), "Find Desktop folder");
    std::filesystem::path directory(desktop);
    CoTaskMemFree(desktop);
    SYSTEMTIME time;
    GetLocalTime(&time);
    wchar_t name[128];
    swprintf_s(name, L"YouCam-%04u%02u%02u-%02u%02u%02u", time.wYear, time.wMonth, time.wDay, time.wHour,
               time.wMinute, time.wSecond);
    auto path = directory / (std::wstring(name) + L".mp4");
    for (int suffix = 2; std::filesystem::exists(path) || std::filesystem::exists(wavePath(path)); ++suffix)
        path = directory / (std::wstring(name) + L"-" + std::to_wstring(suffix) + L".mp4");
    return path;
}
RecordingState Recorder::state() const {
    std::lock_guard lock(mutex_);
    auto result = state_;
    if (state_.phase == Phase::Recording || state_.phase == Phase::Paused)
        result.elapsed = timeline_.time(clock100ns());
    return result;
}
void Recorder::start(Source source, Frames *camera, bool audio, const std::filesystem::path &path,
                     AudioFormat format, bool systemAudio, bool microphoneAudio) {
    if (state().phase != Phase::Idle)
        return;
    if (thread_.joinable())
        thread_.join();
    {
        std::lock_guard lock(mutex_);
        audioFormat_ = systemAudio ? AudioFormat{48000, 2, 3} : format;
        systemAudio_ = audio && systemAudio;
        microphoneAudio_ = audio && microphoneAudio;
        audioEnabled_ = audio;
        state_ = {};
        state_.serial = ++serial_;
        state_.phase = Phase::Starting;
        state_.source = source.name;
        cameraOverlay_ = source.cameraOverlay;
        timeline_.start(clock100ns());
        stop_ = false;
        audio_.clear();
        queuedSamples_ = 0;
    }
    try {
        thread_ = std::thread([this, source, camera, audio, path] { run(source, camera, audio, path); });
    } catch (...) {
        std::lock_guard lock(mutex_);
        state_.phase = Phase::Idle;
        throw;
    }
}
void Recorder::setCameraOverlay(CameraOverlay overlay) {
    std::lock_guard lock(mutex_);
    cameraOverlay_ = overlay;
}
void Recorder::pause(const std::string &reason) {
    std::lock_guard lock(mutex_);
    if (state_.phase != Phase::Recording)
        return;
    timeline_.pause(clock100ns());
    state_.phase = Phase::Paused;
    state_.notice = reason;
    controlChanged_.signal();
}
void Recorder::resume() {
    std::lock_guard lock(mutex_);
    if (state_.phase != Phase::Paused)
        return;
    timeline_.resume(clock100ns());
    state_.phase = Phase::Recording;
    state_.notice.clear();
    controlChanged_.signal();
}
void Recorder::requestStop(const std::string &error) {
    std::lock_guard lock(mutex_);
    if (state_.phase == Phase::Idle || stop_) return;
    stop_ = true;
    const auto now = clock100ns();
    timeline_.pause(now);
    state_.elapsed = timeline_.time(now);
    state_.phase = Phase::Saving;
    if (!error.empty()) state_.error = error;
    controlChanged_.signal();
}
void Recorder::stop(const std::string &error) {
    requestStop(error);
    if (thread_.joinable())
        thread_.join();
}
void Recorder::audio(std::vector<float> samples, int64_t timestamp, bool system) {
    std::lock_guard lock(mutex_);
    if (!audioEnabled_ || state_.phase == Phase::Idle || state_.phase == Phase::Starting ||
        timeline_.drained(clock100ns()) ||
        (system ? !systemAudio_ : !microphoneAudio_))
        return;
    const auto rate = audioFormat_.rate;
    const auto channels = audioFormat_.channels;
    if (samples.empty() || samples.size() % channels) return;
    const auto count = int64_t(samples.size() / channels);
    const auto end = timestamp + (count * 10000000 + rate - 1) / rate;
    auto sampleAt = [&](int64_t qpc) { return ((qpc - timestamp) * rate + 9999999) / 10000000; };
    timeline_.during(timestamp, end, [&](const Timeline::Segment &s) {
        const auto first = sampleAt(std::max(timestamp, s.begin));
        const auto last = std::min(count, sampleAt(std::min(end, s.end)));
        if (last <= first) return;
        auto pcm = first == 0 && last == count ? std::move(samples)
            : std::vector<float>(samples.begin() + first * channels, samples.begin() + last * channels);
        queuedSamples_ += pcm.size();
        audio_.push_back({std::move(pcm), s.time(timestamp + first * 10000000 / rate), system});
    });
    if (queuedSamples_ > size_t(rate) * channels * 5) {
        state_.error = "The encoder cannot keep up with full-resolution recording.";
        audioEnabled_ = false;
        stop_ = true;
        timeline_.pause(clock100ns());
    }
    if (!audio_.empty()) controlChanged_.signal();
}
void Recorder::run(Source source, Frames *camera, bool withAudio, std::filesystem::path path) {
    std::optional<Apartment> apartment;
    Movie movie;
    std::optional<DesktopCapture> capture;
    std::optional<RecordingVideo> video;
    std::unique_ptr<Drawing> drawing;
    AudioMixBuffer mixer(microphoneAudio_);
    auto writeMixUntil = [&](int64_t until) {
        for (;;) {
            auto time = mixer.timestamp();
            auto samples = mixer.take(until);
            if (samples.empty()) return;
            movie.audio(samples, time);
        }
    };
    try {
        // The compositor runs on this worker, independently of preview visibility.
        apartment.emplace();
        if (source.kind == SourceKind::Window || desktopSource(source.kind))
            drawing = std::make_unique<Drawing>();
        Frames *frames = camera;
        const bool directStage = source.kind == SourceKind::Stage && camera;
        if (!cameraSource(source.kind) && !directStage) {
            capture.emplace();
            capture->start(source);
            frames = capture->frames.get();
        }
        if (!frames)
            throw std::runtime_error("No camera source is available.");
        std::shared_ptr<const Frame> first;
        auto deadline = clock100ns() + 50000000;
        while (!(first = frames->get(cameraSource(source.kind) || directStage))) {
            {
                std::lock_guard lock(mutex_);
                if (stop_)
                    throw std::runtime_error("Recording cancelled before the first frame.");
            }
            if (clock100ns() > deadline)
                throw std::runtime_error("No full-resolution frame arrived from the selected source.");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        const int turns = source.kind == SourceKind::Portrait
                            ? portraitTurns(first->width, first->height, source.portraitReverse) : 0;
        auto region = cropPixels(turns % 2 ? first->height : first->width,
                                 turns % 2 ? first->width : first->height,
                                 cameraSource(source.kind) ? source.crop : Crop{});
        auto width = evenExtent(region.width), height = evenExtent(region.height);
        const auto sourceWidth = first->width, sourceHeight = first->height;
        first.reset();
        movie.start(path, width, height, withAudio, audioFormat_);
        video.emplace(source, width, height, turns, cameraSource(source.kind) || directStage);
        {
            std::lock_guard lock(mutex_);
            if (stop_) throw std::runtime_error("Recording cancelled during encoder startup.");
            state_.width = width;
            state_.height = height;
            state_.codec = movie.codec;
            timeline_.start(clock100ns());
            state_.phase = Phase::Recording;
        }
        HANDLE events[]{controlChanged_.handle(), frames->changedEvent(), camera ? camera->changedEvent() : nullptr};
        const DWORD eventCount = camera && camera != frames ? 3 : 2;
        bool drained = false;
        Timeline videoTimeline;
        while (true) {
            std::deque<AudioPacket> packets;
            bool stopping;
            CameraOverlay overlay;
            int64_t elapsed, mixUntil;
            // Wake on actual publications and control/audio changes. The timeout
            // advances a static picture and checks hidden/closed windows.
            if (WaitForMultipleObjects(drained ? 1 : eventCount, events, FALSE, drained ? 150 : 33) == WAIT_FAILED)
                throw std::runtime_error("Cannot wait for captured frames.");
            {
                std::lock_guard lock(mutex_);
                const auto now = clock100ns();
                drained = timeline_.drained(now);
                stopping = stop_ && drained;
                elapsed = timeline_.time(now);
                mixUntil = systemAudio_ ? timeline_.time(now - Timeline::deliveryWindow) / 100000 * 100000 : 0;
                videoTimeline = timeline_;
                overlay = cameraOverlay_;
                packets.swap(audio_);
                queuedSamples_ = 0;
            }
            for (auto &packet : packets) {
                if (systemAudio_) mixer.append(packet.samples, packet.time, packet.system);
                else movie.audio(packet.samples, packet.time);
            }
            if (systemAudio_) {
                // Give both WASAPI clients time to deliver. A quiet output
                // still contributes correctly timed silence.
                writeMixUntil(drained ? elapsed : mixUntil);
            }
            if (stopping)
                break;
            if (!videoTimeline.paused() && windowSource(source.kind)) {
                if (!IsWindow(source.window))
                    throw std::runtime_error(
                        "The selected window was closed. Received frames have been saved.");
                if (hiddenWindow(source.window)) {
                    pause("Window hidden or minimized. Restore it and press Resume.");
                    continue;
                }
            }
            if (drained)
                continue;
            auto frame = frames->get(cameraSource(source.kind) || directStage);
            if (!frame)
                continue;
            if ((!windowSource(source.kind) || directStage) &&
                (frame->width != sourceWidth || frame->height != sourceHeight))
                throw std::runtime_error(
                    "The source resolution changed. Start a new recording to use the new native resolution.");
            std::shared_ptr<const Frame> cameraFrame;
            if (overlay.enabled && (source.kind == SourceKind::Window || desktopSource(source.kind))) {
                cameraFrame = camera ? camera->get(true) : nullptr;
                if (!cameraFrame)
                    throw std::runtime_error("No live webcam frame is available for the recording.");
            }
            video->receive(movie, frame, cameraFrame, overlay, videoTimeline, elapsed);
        }
    } catch (const std::exception &error) {
        std::lock_guard lock(mutex_);
        if (state_.error.empty()) state_.error = error.what();
    } catch (...) {
        std::lock_guard lock(mutex_);
        state_.error = "Windows could not capture the selected source.";
    }
    {
        std::lock_guard lock(mutex_);
        // Freeze before capture shutdown/finalization, which can take time.
        timeline_.pause(clock100ns());
        state_.elapsed = timeline_.time(clock100ns());
        state_.phase = Phase::Saving;
        audioEnabled_ = false;
    }
    if (capture) capture->stop();
    try {
        if (systemAudio_ && video) {
            // Also flush the short mixing buffer after device loss or a video
            // error; those paths can bypass the normal stopping iteration.
            writeMixUntil(state().elapsed);
        }
    } catch (const std::exception &error) {
        std::lock_guard lock(mutex_);
        state_.error += std::string(" ") + error.what();
    }
    try {
        if (video) video->finish(movie, state().elapsed);
    } catch (const std::exception &error) {
        std::lock_guard lock(mutex_);
        state_.error += std::string(" ") + error.what();
    }
    // Finalize even after device loss or a failed last frame, so useful frames
    // remain playable.
    try {
        movie.finish();
        if (movie.videoFrames_) {
            std::lock_guard lock(mutex_);
            state_.saved = path;
            state_.cameraFrames = video->cameraFrames;
            if (withAudio) state_.audioMaster = wavePath(path);
        }
    } catch (const std::exception &error) {
        std::lock_guard lock(mutex_);
        state_.error += std::string(" ") + error.what();
    }
    if (!movie.videoFrames_) {
        try { movie.discardEmptyFiles(); } catch (...) {}
    }
    {
        std::lock_guard lock(mutex_);
        state_.phase = Phase::Idle;
        audio_.clear();
        queuedSamples_ = 0;
    }
}
} // namespace youcam
