#include "recorder.h"
#include "visuals.h"
#include "camera.h"
#include "audio.h"
#include <array>
#include <iostream>
using namespace youcam;
namespace {
void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}
std::vector<int64_t> markers(const std::filesystem::path &path, bool audio, int64_t expectedFrames = 0,
                             std::vector<int64_t> *audioEnds = nullptr) {
    ComPtr<IMFSourceReader> reader;
    check(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader), "Read sync fixture");
    DWORD stream = DWORD(audio ? MF_SOURCE_READER_FIRST_AUDIO_STREAM : MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    check(reader->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE), "Deselect streams");
    check(reader->SetStreamSelection(stream, TRUE), "Select sync stream");
    ComPtr<IMFMediaType> type;
    check(MFCreateMediaType(&type), "Create decoded sync format");
    type->SetGUID(MF_MT_MAJOR_TYPE, audio ? MFMediaType_Audio : MFMediaType_Video);
    type->SetGUID(MF_MT_SUBTYPE, audio ? MFAudioFormat_PCM : MFVideoFormat_NV12);
    if (audio) {
        type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 1);
        type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 2);
        type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 96000);
    }
    check(reader->SetCurrentMediaType(stream, nullptr, type.Get()), "Decode sync stream");
    std::vector<int64_t> result;
    int64_t previous = -1;
    int64_t videoFrames = 0;
    for (;;) {
        DWORD flags = 0;
        LONGLONG time = 0;
        ComPtr<IMFSample> sample;
        check(reader->ReadSample(stream, 0, nullptr, &flags, &time, &sample), "Read sync sample");
        if (sample) {
            require(time > previous, "Encoded stream timestamps must increase.");
            if (audio && previous < 0)
                require(time == 0, "Audio must start at zero, including delayed microphone startup.");
            if (!audio) {
                // Inspect every decoded sample, not just the advertised frame rate.
                // The MP4 timescale can round a 100 ns timestamp by one tick.
                require(std::abs(time - videoFrames * 10000000 / 30) < 400,
                        "Saved video is not continuous 30 fps CFR starting at zero.");
                LONGLONG duration = 0;
                check(sample->GetSampleDuration(&duration), "Read encoded frame duration");
                require(std::abs(duration - 10000000 / 30) < 400,
                        "A saved frame has variable duration.");
                ++videoFrames;
            }
            previous = time;
            ComPtr<IMFMediaBuffer> buffer;
            check(sample->ConvertToContiguousBuffer(&buffer), "Get sync pixels/PCM");
            BYTE *bytes = nullptr;
            DWORD length = 0;
            check(buffer->Lock(&bytes, nullptr, &length), "Lock sync sample");
            int64_t hit = -1, last = -1;
            if (audio) {
                auto pcm = reinterpret_cast<const int16_t *>(bytes);
                for (DWORD i = 0; i < length / 2; ++i) {
                    if (std::abs(int(pcm[i])) > 3000) {
                        last = time + int64_t(i) * 10000000 / 48000;
                        if (hit < 0) hit = last;
                        if (!audioEnds) break;
                    }
                }
            } else if (length && bytes[0] > 180) hit = time;
            buffer->Unlock();
            // Each marker lasts 100 ms. Coalesce AAC packets / video frames.
            if (hit >= 0) {
                if (result.empty() || hit - result.back() > 5000000) {
                    result.push_back(hit);
                    if (audioEnds) audioEnds->push_back(last);
                } else if (audioEnds) audioEnds->back() = last;
            }
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    if (!audio && expectedFrames)
        require(videoFrames == expectedFrames, "CFR conversion changed the recording duration/frame count.");
    return result;
}
void longRecording(const std::filesystem::path &path, bool stress = false) {
    const auto started = std::chrono::steady_clock::now();
    const uint32_t width = stress ? 1920 : 64, height = stress ? 1200 : 48;
    const int seconds = stress ? 600 : 60;
    Movie movie;
    movie.start(path, width, height, true);
    // Encode a synthetic capture timeline as fast as the machine can sustain.
    // Irregular intervals, delayed first image and 125 ms microphone startup.
    const int64_t end = int64_t(seconds) * 10000000;
    const int64_t cues[] = {5000000, end / 2 + 5000000, end - 5000000};
    constexpr int64_t steps[] = {670000, 1010000, 720000, 950000, 830000};
    int64_t audioSample = 6000;
    int cadence = 0;
    int nextProgress = 60;
    for (int64_t time = 700000; time < end;) {
        auto next = std::min(end, time + steps[cadence++ % 5]);
        bool lit = false;
        for (auto cue : cues) {
            lit |= time >= cue && time < cue + 1000000;
            for (auto transition : {cue, cue + 1000000})
                if (transition > time) next = std::min(next, transition);
        }
        Frame frame(width, height);
        if (lit) std::fill(frame.bgra.begin(), frame.bgra.end(), uint8_t(255));
        else if (stress) {
            // Moving textured content exercises full-resolution conversion
            // and encoding; luma stays below the synchronization marker threshold.
            for (uint32_t y = 0; y < height; ++y) for (uint32_t x = 0; x < width; ++x) {
                const auto p = (size_t(y) * width + x) * 4;
                const uint8_t texture = uint8_t((x * 31u + y * 17u) % 48u);
                const bool box = (x + uint32_t(cadence) * 9u) % width < 320 && y > 200 && y < 700;
                frame.bgra[p] = texture + (box ? 60 : 0);
                frame.bgra[p + 1] = texture + (box ? 30 : 0);
                frame.bgra[p + 2] = texture;
                frame.bgra[p + 3] = 255;
            }
        }
        movie.video(frame, time, next - time);
        const auto audioEnd = next * 48000 / 10000000;
        while (audioSample < audioEnd) {
            std::vector<float> sound(size_t(std::min<int64_t>(4800, audioEnd - audioSample)), 0);
            for (size_t i = 0; i < sound.size(); ++i) {
                const auto sampleTime = (audioSample + int64_t(i)) * 10000000 / 48000;
                for (auto cue : cues)
                    if (sampleTime >= cue && sampleTime < cue + 1000000)
                        sound[i] = float((12000.0 / 32768) * std::sin((audioSample + int64_t(i)) *
                                                          6.283185307179586 * 1000 / 48000));
            }
            movie.audio(sound, audioSample * 10000000 / 48000);
            audioSample += int64_t(sound.size());
        }
        time = next;
        if (stress && time / 10000000 >= nextProgress) {
            const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
            std::cout << "Encoded " << nextProgress << '/' << seconds << " seconds; " << wall
                      << " seconds wall time" << std::endl;
            nextProgress += 60;
        }
    }
    movie.finish();
    const auto encodeSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::cout << "Finalized in " << encodeSeconds << " s (" << seconds / encodeSeconds
              << "x real time); decoding all frames and audio." << std::endl;
    auto video = markers(path, false, int64_t(seconds) * 30), audio = markers(path, true);
    auto master = markers(wavePath(path), true);
    require(master.size() == 3, "Lossless WAV lost a synchronization marker.");
    require(video.size() == 3 && audio.size() == 3, "Long recording lost a synchronization marker.");
    for (size_t i = 0; i < video.size(); ++i) {
        require(std::abs(video[i] - cues[i]) < 400, "Video cue moved on the constant-rate timeline.");
        require(std::abs(video[i] - audio[i]) < 600000, "Audio/video synchronization drifted over time.");
        require(std::abs(master[i] - cues[i]) < 1000, "Lossless WAV moved a cue on the timeline.");
        std::cout << "Cue " << i + 1 << " at " << cues[i] / 10000000.0 << " s: signed A/V skew "
                  << (video[i] - audio[i]) / 10000.0 << " ms\n";
    }
    const auto drift = (video.back() - audio.back()) - (video.front() - audio.front());
    require(std::abs(drift) < 200000, "A/V offset drifted by more than 20 ms during the recording.");
    std::cout << "PASS: " << seconds << " seconds at " << width << 'x' << height << ", exactly "
              << seconds * 30 << " frames, delayed microphone, three aligned cues; drift "
              << drift / 10000.0 << " ms.\n";
}
void audioClockGaps(const std::filesystem::path &path) {
    Movie movie;
    movie.start(path, 64, 48, true);
    // Capture clocks need not match the nominal sample rate exactly. Preserve
    // both a missing packet and cumulative one-sample gaps in AAC as in WAV.
    constexpr int64_t rate = 48000, end = 6 * rate;
    const int64_t cues[] = {rate / 2, rate * 5 / 2, rate * 11 / 2};
    for (int64_t frameIndex = 0; frameIndex < 180; ++frameIndex) {
        Frame frame(64, 48);
        const auto time = frameIndex * 10000000 / 30;
        for (auto cue : cues)
            if (time >= cue * 10000000 / rate && time < (cue + 4800) * 10000000 / rate)
                std::fill(frame.bgra.begin(), frame.bgra.end(), uint8_t(255));
        movie.video(frame, time, 333334);
    }
    for (int64_t start = 0; start < end; start += 481) {
        if (start >= rate && start < rate + rate / 5) continue;
        std::vector<float> samples(size_t(std::min<int64_t>(480, end - start)), 0);
        for (size_t i = 0; i < samples.size(); ++i)
            for (auto cue : cues)
                if (start + int64_t(i) >= cue && start + int64_t(i) < cue + 4800)
                    samples[i] = float(.36 * std::sin((start + i) * 6.283185307179586 * 1000 / rate));
        movie.audio(samples, start * 10000000 / rate);
    }
    movie.finish();
    const auto video = markers(path, false, 180);
    const auto audio = markers(path, true);
    const auto master = markers(wavePath(path), true);
    require(video.size() == 3 && audio.size() == 3 && master.size() == 3,
            "Audio clock-gap fixture lost a marker.");
    for (size_t i = 0; i < audio.size(); ++i) {
        std::cout << "Clock-gap cue " << i + 1 << ": AAC minus WAV "
                  << (audio[i] - master[i]) / 10000.0 << " ms\n";
        require(std::abs(audio[i] - master[i]) < 100000,
                "AAC removed capture-clock gaps and moved speech relative to WAV/video.");
    }
}
void segment(Recorder &recorder, Frames &frames, int64_t base, bool irregular, int audioMode = 0) {
    constexpr int64_t delay = 1800000; // Simulated camera delivery delay: 180 ms.
    int audioPacket = 0, videoFrame = 0;
    int systemPacket = 0;
    int cadence = 0;
    constexpr int steps[] = {2, 3, 2, 3, 4, 1}; // About 12 fps, like the affected recordings.
    auto deadline = base + 12000000;
    while (clock100ns() < deadline) {
        auto now = clock100ns();
        while (base + int64_t(audioPacket + 1) * 100000 <= now) {
            auto time = base + int64_t(audioPacket) * 100000;
            std::vector<float> sound(480, 0);
            if (audioPacket >= 50 && audioPacket < 60)
                for (size_t i = 0; i < sound.size(); ++i)
                    sound[i] = float((12000.0 / 32768) * std::sin((i + audioPacket * 480) * 6.283185307179586 * 1000 / 48000));
            if (audioMode) {
                std::vector<float> stereo(sound.size() * 2);
                for (size_t i = 0; i < sound.size(); ++i)
                    stereo[i * 2] = stereo[i * 2 + 1] = sound[i];
                recorder.audio(std::move(stereo), time);
            } else recorder.audio(std::move(sound), time);
            ++audioPacket;
        }
        // Loopback arrives 80 ms after the microphone, on its own callback
        // schedule, yet its capture timestamp belongs at the same video cue.
        while (audioMode && base + int64_t(systemPacket + 1) * 100000 + 800000 <= now) {
            if (audioMode < 3) {
                std::vector<float> sound(960, 0);
                if (systemPacket >= 50 && systemPacket < 60)
                    for (size_t i = 0; i < 480; ++i)
                        sound[i * 2] = sound[i * 2 + 1] = float((12000.0 / 32768) *
                            std::sin((i + systemPacket * 480) * 6.283185307179586 * 1000 / 48000));
                recorder.audio(std::move(sound), base + int64_t(systemPacket) * 100000, true);
            }
            ++systemPacket;
        }
        while (base + int64_t(videoFrame) * 10000000 / 30 + delay <= now) {
            Frame frame(64, 48);
            frame.capturedAt = base + int64_t(videoFrame) * 10000000 / 30;
            if (videoFrame >= 15 && videoFrame < 18) std::fill(frame.bgra.begin(), frame.bgra.end(), uint8_t(255));
            frames.put(std::move(frame));
            videoFrame += irregular ? steps[cadence++ % 6] : 1;
        }
        Sleep(2);
    }
}

void microphoneClockOverlap(const std::filesystem::path &path) {
    Frames frames;
    frames.put(Frame(64, 48));
    Recorder recorder;
    recorder.start({SourceKind::Camera}, &frames, true, path);
    for (int i = 0; i < 500 && recorder.state().phase == Phase::Starting; ++i) Sleep(10);
    require(recorder.state().phase == Phase::Recording, "Cannot start microphone clock test.");
    const auto base = clock100ns();
    int packet = 0, picture = 0;
    // Exaggerate a fast device clock: 492 samples per 10 ms QPC interval.
    // Each successive packet overlaps its predecessor by 12 nominal samples.
    while (clock100ns() < base + 35500000) {
        auto elapsed = clock100ns() - base;
        while (int64_t(packet + 1) * 100000 <= elapsed) {
            std::vector<float> pcm(492);
            for (int i = 0; i < int(pcm.size()); ++i) {
                int sample = packet * 480 + i;
                if (sample % 48000 >= 12000 && sample % 48000 < 16800)
                    pcm[i] = float(.36 * std::sin(sample * 6.283185307179586 * 1000 / 48000));
            }
            recorder.audio(std::move(pcm), base + int64_t(packet++) * 100000);
        }
        while (int64_t(picture) * 10000000 / 30 <= elapsed) {
            Frame image(64, 48);
            image.capturedAt = base + int64_t(picture) * 10000000 / 30;
            if (picture % 30 >= 8 && picture % 30 <= 10)
                std::fill(image.bgra.begin(), image.bgra.end(), uint8_t(255));
            frames.put(std::move(image));
            ++picture;
        }
        Sleep(1);
    }
    recorder.stop();
    require(recorder.state().error.empty(), "Microphone clock recording failed.");
    auto video = markers(path, false), aac = markers(path, true), wav = markers(wavePath(path), true);
    require(video.size() == 4 && aac.size() == 4 && wav.size() == 4, "Overlapping packets displaced or lost a cue.");
    for (size_t i = 0; i < wav.size(); ++i) {
        require(std::abs((wav[i] - wav.front()) - int64_t(i) * 10000000) < 2000,
                "Microphone packets drifted off their capture clock.");
        require(std::abs(wav[i] - aac[i]) < 10000, "AAC and WAV disagree on an overlapping microphone packet.");
        require(std::abs(video[i] - aac[i]) < 350000, "Camera/audio skew exceeds one video frame.");
    }
    std::cout << "PASS: overlapping microphone packets stay on the capture clock for both audio tracks.\n";
}
void delayedBoundaries(const std::filesystem::path &path, bool mixed) {
    Frames frames;
    frames.put(Frame(64, 48));
    Recorder recorder;
    recorder.start({SourceKind::Camera}, &frames, true, path, {}, mixed);
    for (int i = 0; i < 500 && recorder.state().phase == Phase::Starting; ++i) Sleep(10);
    require(recorder.state().phase == Phase::Recording, "Cannot start boundary recording.");
    for (int cue = 0; cue < 2; ++cue) {
        Frame dark(64, 48);
        dark.capturedAt = clock100ns();
        frames.put(std::move(dark));
        Sleep(850);
        const auto capture = clock100ns() - 900000;
        if (cue == 0) recorder.pause();
        else recorder.requestStop();
        Sleep(40);
        Frame lit(64, 48);
        lit.capturedAt = capture;
        std::fill(lit.bgra.begin(), lit.bgra.end(), uint8_t(255));
        frames.put(std::move(lit));
        const int channels = mixed ? 2 : 1;
        // The first 90 ms belong to the movie. The remaining 60 ms fall
        // inside the pause or after Stop and must be discarded.
        std::vector<float> tone(7200 * channels);
        for (size_t i = 0; i < tone.size(); ++i)
            tone[i] = float(.45 * std::sin((i / channels) * 6.283185307179586 * 1000 / 48000));
        recorder.audio(std::move(tone), capture, mixed);
        if (cue == 0) {
            Sleep(70);
            recorder.resume();
        }
    }
    recorder.stop();
    const auto state = recorder.state();
    require(state.error.empty(), state.error.c_str());
    std::vector<int64_t> ends;
    auto video = markers(path, false), aac = markers(path, true), wav = markers(wavePath(path), true, 0, &ends);
    require(video.size() == 2 && aac.size() == 2 && wav.size() == 2,
            "Late delivery at Pause or Stop erased a captured marker.");
    for (size_t i = 0; i < video.size(); ++i) {
        require(std::abs(video[i] - aac[i]) < 350000 && std::abs(aac[i] - wav[i]) < 15000,
                "Late boundary packets lost synchronization.");
        require(ends[i] - wav[i] > 700000 && ends[i] - wav[i] < 1250000,
                "Boundary trimming lost active sound or retained samples from the pause.");
    }
    std::cout << "PASS: delayed camera and " << (mixed ? "loopback" : "microphone")
              << " markers survived both Pause and Stop.\n";
}
void deviceSync(const std::filesystem::path &path, const std::wstring &cameraName, const std::wstring &micName,
                int seconds) {
    require(seconds >= 7 && seconds <= 1800, "Choose a device run of 7 to 1800 seconds.");
    auto select = [](const std::vector<Device> &devices, const std::wstring &name) {
        for (const auto &device : devices)
            if (device.name.find(name) != std::wstring::npos) return device;
        throw std::runtime_error("Device unavailable: " + narrow(name));
    };
    const auto lens = select(Camera::devices(), cameraName), input = select(Microphone::devices(), micName);
    const int64_t length = int64_t(seconds) * 10000000;
    const std::array<int64_t, 4> cues{5500000, length / 3, length * 2 / 3, length - 5500000};
    auto markerAt = [&](int64_t offset) -> int {
        for (int i = 0; i < int(cues.size()); ++i)
            if (offset >= cues[i] && offset < cues[i] + 1200000) return i;
        return -1;
    };
    std::array<int64_t, 4> firstCapture{};
    std::atomic<int64_t> origin{0};
    Frames frames;
    CaptureBuffers cards;
    Recorder recorder;
    AudioFormat format;
    Camera camera;
    Microphone mic;
    // Keep packet sizes, native resolution, driver clocks and delivery latency.
    // Only synthetic markers are written to disk.
    camera.onFrame = [&] {
        auto frame = camera.frames.get();
        auto card = cards.acquire(frame->width, frame->height);
        card->capturedAt = frame->capturedAt;
        const auto start = origin.load();
        const auto offset = frame->capturedAt - start;
        const int cue = start ? markerAt(offset) : -1;
        if (cue >= 0 && !firstCapture[cue]) firstCapture[cue] = offset;
        for (uint32_t y = 0; y < std::min(32u, card->height); ++y)
            std::fill_n(card->bgra.data() + size_t(y) * card->width * 4,
                        std::min(32u, card->width) * 4, uint8_t(cue >= 0 ? 255 : 0));
        frames.put(std::move(card));
    };
    mic.samples = [&](std::vector<float> packet, int64_t time) {
        const auto start = origin.load();
        if (!start) return;
        for (size_t i = 0; i < packet.size(); i += format.channels) {
            const auto offset = time - start + int64_t(i / format.channels) * 10000000 / format.rate;
            float value = markerAt(offset) < 0 ? 0.f : float(.36 * std::sin(offset * 6.283185307179586 / 10000));
            std::fill_n(packet.data() + i, format.channels, value);
        }
        recorder.audio(std::move(packet), time);
    };
    camera.start(lens.id);
    mic.start(input.id);
    format = mic.format();
    recorder.start({SourceKind::Camera}, &frames, true, path, format);
    for (int i = 0; i < 850 && recorder.state().phase == Phase::Starting; ++i) Sleep(10);
    require(recorder.state().phase == Phase::Recording, "Device sync recording did not start.");
    origin = clock100ns();
    Sleep(seconds * 500 - 250);
    recorder.pause();
    Sleep(500);
    recorder.resume();
    Sleep(seconds * 500 - 250);
    recorder.stop();
    auto state = recorder.state();
    const bool driverTime = camera.deviceTimestamps;
    camera.shutdown();
    mic.shutdown();
    require(state.error.empty(), state.error.c_str());
    const auto micError = mic.error();
    require(micError.empty(), micError.c_str());
    const auto video = markers(path, false), aac = markers(path, true), wav = markers(wavePath(path), true);
    require(video.size() == cues.size() && aac.size() == cues.size() && wav.size() == cues.size(),
            "Device run lost a marker before or after Pause.");
    std::cout << narrow(lens.name) << " " << state.width << 'x' << state.height
              << (driverTime ? " (driver QPC), " : " (estimated time), ") << narrow(input.name) << " "
              << format.rate << " Hz / " << format.channels << " ch, " << seconds << " s wall time\n";
    for (size_t i = 0; i < cues.size(); ++i) {
        const auto phase = firstCapture[i] - cues[i];
        const auto skew = video[i] - aac[i];
        std::cout << "Cue " << i + 1 << ": video minus AAC " << skew / 10000.0
                  << " ms, AAC minus WAV " << (aac[i] - wav[i]) / 10000.0
                  << " ms, first camera sample after cue " << phase / 10000.0 << " ms\n";
        require(firstCapture[i] && std::abs(skew - phase) < 350000,
                "The recording added more than one frame of A/V skew to the device capture.");
        require(std::abs(aac[i] - wav[i]) < 15000, "The device's AAC and WAV markers differ.");
    }
}
void desktopMotionWithHeldCamera(const std::filesystem::path &path) {
    const auto display = monitors().front();
    RECT area{display.rect.left + 64, display.rect.top + 64, display.rect.left + 224, display.rect.top + 184};
    HWND card = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"YouCam motion test",
                                WS_POPUP | WS_VISIBLE | SS_BLACKRECT, area.left, area.top, rectWidth(area),
                                rectHeight(area), nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    require(card != nullptr, "Cannot create desktop motion fixture.");
    struct CloseWindowOnExit { HWND h; ~CloseWindowOnExit() { DestroyWindow(h); } } close{card};
    Source source{SourceKind::Region, display.handle, nullptr, area, L"Desktop motion fixture"};
    source.cameraOverlay = {true, PlainCameraShape, false};
    source.cameraOverlay.absolute = true;
    source.cameraOverlay.left = 100;
    source.cameraOverlay.top = 66;
    source.cameraOverlay.width = source.cameraOverlay.height = 40;
    Frames webcam;
    Frame initial(40, 40);
    initial.capturedAt = clock100ns();
    webcam.put(std::move(initial));
    Recorder recorder;
    recorder.start(source, &webcam, false, path);
    for (int i = 0; i < 500 && recorder.state().phase == Phase::Starting; ++i) Sleep(10);
    require(recorder.state().phase == Phase::Recording, "Cannot start desktop motion test.");
    Frame held(40, 40);
    held.capturedAt = clock100ns();
    webcam.put(std::move(held));
    for (int pulse = 0; pulse < 2; ++pulse) {
        Sleep(480);
        SetWindowLongPtrW(card, GWL_STYLE, WS_POPUP | WS_VISIBLE | SS_WHITERECT);
        RedrawWindow(card, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        Sleep(180);
        SetWindowLongPtrW(card, GWL_STYLE, WS_POPUP | WS_VISIBLE | SS_BLACKRECT);
        RedrawWindow(card, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    }
    Sleep(180);
    recorder.stop();
    require(recorder.state().error.empty(), "The held webcam stopped the desktop recording.");
    const auto pulses = markers(path, false);
    require(pulses.size() == 2, "Screen motion was lost between webcam frames.");
    std::filesystem::remove(path);
    std::cout << "PASS: independent desktop updates with a stationary webcam.\n";
}
}
int main(int argc, char **argv) {
    std::filesystem::path path;
    const bool stress = argc == 2 && std::string(argv[1]) == "--stress";
    const bool desktop = argc == 2 && std::string(argv[1]) == "--desktop";
    const bool mixedRun = argc == 2 && std::string(argv[1]) == "--mixed";
    const bool keep = stress || (argc == 2 && std::string(argv[1]) == "--keep");
    try {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        Apartment apartment;
        check(MFStartup(MF_VERSION), "Start multimedia");
        const auto prefix = std::filesystem::temp_directory_path() /
                            (L"YouCam-sync-" + std::to_wstring(GetCurrentProcessId()));
        const bool devices = (argc == 4 || argc == 5) && std::string(argv[1]) == "--devices";
        if (devices || (argc == 2 && std::string(argv[1]) == "--clock")) {
            path = prefix.wstring() + (devices ? L"-devices.mp4" : L"-overlap.mp4");
            if (devices) deviceSync(path, wide(argv[2]), wide(argv[3]), argc == 5 ? std::stoi(argv[4]) : 7);
            else microphoneClockOverlap(path);
            std::filesystem::remove(path);
            std::filesystem::remove(wavePath(path));
            if (!devices) for (bool mixed : {false, true}) {
                delayedBoundaries(path, mixed);
                std::filesystem::remove(path);
                std::filesystem::remove(wavePath(path));
            }
            MFShutdown();
            return 0;
        }
        if (desktop) {
            desktopMotionWithHeldCamera(prefix.wstring() + L"-motion.mp4");
            const auto display = monitors().front();
            for (auto kind : {SourceKind::Screen, SourceKind::Region}) {
                path = prefix.wstring() + (kind == SourceKind::Screen ? L"-screen.mp4" : L"-region.mp4");
                Source source{kind, display.handle, nullptr, display.rect, L"Desktop lip-sync fixture"};
                if (kind == SourceKind::Region) {
                    source.area.right = source.area.left + 96;
                    source.area.bottom = source.area.top + 64;
                }
                source.cameraOverlay.enabled = true;
                source.cameraOverlay.absolute = true;
                source.cameraOverlay.shape = PlainCameraShape;
                source.cameraOverlay.mirror = false;
                source.cameraOverlay.width = 64;
                source.cameraOverlay.height = 48;
                Frames frames;
                Frame initial(64, 48);
                initial.capturedAt = clock100ns() - 1800000;
                frames.put(std::move(initial));
                Recorder recorder;
                recorder.start(source, &frames, true, path);
                for (int i = 0; i < 500 && recorder.state().phase == Phase::Starting; ++i) Sleep(10);
                require(recorder.state().phase == Phase::Recording, recorder.state().error.c_str());
                segment(recorder, frames, clock100ns(), false);
                recorder.pause();
                Sleep(120);
                recorder.resume();
                segment(recorder, frames, clock100ns(), true);
                recorder.stop();
                require(recorder.state().error.empty(), recorder.state().error.c_str());
                const auto video = markers(path, false), audio = markers(path, true);
                require(video.size() == 2 && audio.size() == 2, "Screen/region recording lost the independent camera cues.");
                for (size_t i = 0; i < video.size(); ++i) {
                    const auto skew = std::abs(video[i] - audio[i]);
                    std::cout << (kind == SourceKind::Screen ? "Screen" : "Region") << " cue " << i + 1
                              << ": A/V skew " << skew / 10000.0 << " ms" << std::endl;
                    require(skew < 600000, "Desktop preview latency leaked into webcam lip sync.");
                }
                std::filesystem::remove(path);
                std::filesystem::remove(wavePath(path));
            }
            MFShutdown();
            std::cout << "PASS: screen/region lip sync with 180 ms camera delay and pause/resume.\n";
            return 0;
        }
        if (!mixedRun) {
        path = prefix.wstring() + L"-gaps.mp4";
        audioClockGaps(path);
        if (keep) std::cout << "Fixture: " << path << '\n';
        else { std::filesystem::remove(path); std::filesystem::remove(wavePath(path)); }
        path = prefix.wstring() + L"-long.mp4";
        longRecording(path, stress);
        if (keep) std::cout << "Fixture: " << path << '\n';
        else { std::filesystem::remove(path); std::filesystem::remove(wavePath(path)); }
        if (stress) {
            MFShutdown();
            return 0;
        }
        }
        struct Case { bool irregular; SourceKind kind; int audioMode; };
        std::vector<Case> cases;
        if (mixedRun) cases = {{false, SourceKind::Camera, 1}, {true, SourceKind::Stage, 1},
                              {true, SourceKind::Portrait, 2}, {true, SourceKind::Camera, 3},
                              {false, SourceKind::Stage, 4}};
        else for (bool irregular : {false, true})
            for (auto kind : {SourceKind::Camera, SourceKind::Portrait, SourceKind::Stage})
                cases.push_back({irregular, kind, 0});
        for (auto [irregular, kind, audioMode] : cases) {
        path = prefix.wstring() + (kind == SourceKind::Camera ? L"-camera" : kind == SourceKind::Portrait ? L"-portrait" : L"-stage") +
               (irregular ? L"-irregular.mp4" : L"-regular.mp4");
        Frames frames;
        Frame initial(64, 48);
        initial.capturedAt = clock100ns() - 1800000;
        frames.put(std::move(initial));
        Recorder recorder;
        recorder.start({kind, nullptr, kind == SourceKind::Stage ? GetDesktopWindow() : nullptr,
                        {}, L"Delayed synthetic camera/scene"}, &frames, true, path, {},
                        audioMode != 0, audioMode != 2 && audioMode != 4);
        for (int i = 0; i < 500 && recorder.state().phase == Phase::Starting; ++i) Sleep(10);
        require(recorder.state().phase == Phase::Recording, recorder.state().error.c_str());
        segment(recorder, frames, clock100ns(), irregular, audioMode);
        recorder.pause();
        auto paused = recorder.state().elapsed;
        if (audioMode) {
            // Packets received while paused must not leak into either output.
            recorder.audio(std::vector<float>(960, 1), clock100ns(), true);
            recorder.audio(std::vector<float>(960, 1), clock100ns());
        }
        Sleep(120);
        require(recorder.state().elapsed == paused, "Pause must freeze the recording clock.");
        // A white frame captured during the pause arrives after Resume. It must
        // be rejected, otherwise decoding finds an extra unsynchronized marker.
        Frame inFlight(64, 48);
        std::fill(inFlight.bgra.begin(), inFlight.bgra.end(), uint8_t(255));
        inFlight.capturedAt = clock100ns() - 500000;
        recorder.resume();
        frames.put(std::move(inFlight));
        segment(recorder, frames, clock100ns(), irregular, audioMode);
        recorder.stop();
        require(recorder.state().error.empty(), recorder.state().error.c_str());
        auto video = markers(path, false), audio = markers(path, true);
        auto master = markers(wavePath(path), true);
        if (audioMode == 4) {
            require(audio.empty() && master.empty(), "Disabled microphone or paused PC audio leaked into a quiet recording.");
            require(video.size() == 2, "Quiet PC audio must not stall video recording.");
            std::filesystem::remove(path);
            std::filesystem::remove(wavePath(path));
            continue;
        }
        require(master.size() == 2, "Lossless WAV lost a pause/resume marker.");
        require(video.size() == 2 && audio.size() == 2, "Expected two matching A/V markers, including after Resume.");
        for (size_t i = 0; i < video.size(); ++i) {
            auto skew = std::abs(video[i] - audio[i]);
            std::cout << "Marker " << i + 1 << ": A/V skew " << skew / 10000.0 << " ms\n";
            require(skew < 600000, "Camera delivery delay leaked into recorded lip sync.");
            require(std::abs(master[i] - video[i]) < 600000, "Lossless WAV lost pause/resume synchronization.");
        }
        require(video[1] - video[0] < 14000000, "Paused time leaked into the saved video.");
        if (keep) std::cout << "Fixture: " << path << '\n';
        else { std::filesystem::remove(path); std::filesystem::remove(wavePath(path)); }
        }
        MFShutdown();
        std::cout << "PASS: decoded 30 fps CFR and lip sync with delayed/irregular video and pause/resume.\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        if (!path.empty()) { std::error_code ignored; std::filesystem::remove(path, ignored); }
        return 1;
    }
}
