#include "recorder.h"
#include "audio_mix.h"
#include "audio.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <fstream>
#include <iostream>
#include <cstring>
using namespace youcam;
namespace {
void require(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }
void packetClockTest() {
    constexpr int64_t origin = 90000000;
    constexpr int64_t period = 100000; // 480 frames at 48 kHz.
    const AudioFormat stereo{48000, 2, 3};
    AudioPacketClock clock(stereo);
    std::vector<float> signal(960);
    for (size_t i = 0; i < signal.size(); ++i) signal[i] = float(std::sin(i * .037));
    constexpr int jitter[] = {0, 3600, -800, 200, -500, 300};
    for (int i = 0; i < 1200; ++i) {
        const auto start = origin + i * period;
        // The DJI sends consecutive frames with QPC readings that fluctuate
        // by about 20 samples. A late or untimed packet is still continuous.
        auto packet = signal;
        const auto placed = clock.place(packet, i * 480, i % 53 == 2 ? 0 : start + jitter[i % 6],
                                        start + (i % 53 == 2 ? 900000 : period), i == 0);
        require(placed == start && packet == signal, "Timestamp jitter cut or stretched contiguous PCM.");
    }
    auto packet = signal;
    auto resume = origin + 1201 * period;
    require(clock.place(packet, 1201 * 480, resume, resume + period, false) == resume,
            "A missing device packet must keep its gap.");
    resume += 20 * period;
    require(clock.place(packet, 1202 * 480, resume, resume + period, false) == resume,
            "Loopback must retain the silent interval between active streams.");
    resume += 3 * period;
    require(clock.place(packet, 0, resume, resume + period, true) == resume,
            "A restarted device must establish a new capture time.");
    for (const int drift : {-50, 50}) { // +/- 500 ppm, ten minutes.
        AudioPacketClock drifting(stereo);
        int64_t written = 0;
        for (int i = 0; i < 60000; ++i) {
            packet = signal;
            const auto measured = origin + int64_t(i) * (period + drift);
            const auto time = drifting.place(packet, i * 480, measured, measured + period, false);
            require(time == origin + (written * 10000000 + 24000) / 48000,
                    "Drift correction created an overlap or gap.");
            require(std::abs(time - measured) < 15000, "Audio drift accumulated against the video clock.");
            require(packet[0] == signal[0] && packet[1] == signal[1] &&
                    packet[packet.size() - 2] == signal[958] && packet.back() == signal.back(),
                    "Drift correction changed the join between packets.");
            written += packet.size() / 2;
        }
    }
}
void mixerTest() {
    AudioMixBuffer mix(true);
    // Independent callbacks arrive in either order, but simultaneous samples
    // must be summed at the same instant, with stereo and gain headroom intact.
    mix.append({.5f, -.5f, .25f, -.25f}, 1000000, true);
    mix.append({.25f, .5f, .5f, .25f}, 1000000, false);
    auto silence = mix.take(1000000);
    require(silence.size() == 9600 && std::all_of(silence.begin(), silence.end(), [](float v) { return v == 0; }),
            "Mixed audio must preserve real startup delay.");
    auto sum = mix.take(1000417);
    require(sum == std::vector<float>({.375f, 0, .375f, 0}),
            "PC and microphone must mix, not concatenate, without losing stereo.");
    mix.append({1, 1}, 1000000, false); // Duplicate/late data cannot move committed audio.
    mix.append({.5f, -.5f}, 1000417, true);
    require(mix.take(1000625) == std::vector<float>({.25f, -.25f}),
            "An absent microphone must not block PC audio or duplicate old packets.");
    AudioMixBuffer pcOnly(false);
    pcOnly.append({.75f, -.5f}, 0, true);
    pcOnly.append({.75f, -.5f}, 417, true); // One sample clock gap.
    require(pcOnly.take(625) == std::vector<float>({.75f, -.5f, .75f, -.5f, .75f, -.5f}),
            "PC-only gain and sub-ms clock continuity must be preserved.");
    pcOnly.append({.25f, -.25f}, 100000, true); // Real missing packet.
    auto gap = pcOnly.take(100208);
    require(gap.size() == 478 * 2 && gap[0] == 0 && gap[gap.size() - 2] == .25f,
            "Missing PC packets must remain timed silence.");
    // Quiet PC endpoints may deliver no callbacks at all, including at Stop.
    AudioMixBuffer quiet(false);
    require(quiet.take(100000).size() == 960 && quiet.take(100000).empty(),
            "A quiet PC must produce continuous audio once, with no wait or duplication.");
    AudioMixBuffer independent(true);
    independent.append(std::vector<float>(960, .5f), 0, false);
    independent.append(std::vector<float>(960, -.25f), 0, true);
    auto data = independent.take(100000);
    require(data.size() == 960 && std::all_of(data.begin(), data.end(), [](float v) { return v == .125f; }),
            "Packet arrival order must not change mixed samples.");
}
void captureDevices() {
    std::atomic<size_t> pcSamples{0};
    youcam::Microphone pc;
    pc.samples = [&](auto packet, int64_t timestamp) {
        require(timestamp > 0 && packet.size() % 2 == 0, "Invalid PC loopback packet.");
        pcSamples += packet.size();
    };
    pc.start(L"", true, true);
    auto format = pc.format();
    require(format.rate == 48000 && format.channels == 2 && !pc.raw(),
            "PC loopback must use stereo conversion without microphone RAW effects.");
    // Drive the endpoint with silent render buffers: exercise actual loopback
    // callbacks without playing a sound or retaining the user's audio.
    ComPtr<IMMDeviceEnumerator> enumerator;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                           IID_PPV_ARGS(&enumerator)), "Create playback enumerator");
    ComPtr<IMMDevice> output;
    check(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &output), "Get default output");
    ComPtr<IAudioClient> player;
    check(output->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &player), "Activate test playback");
    WAVEFORMATEX playbackFormat{WAVE_FORMAT_IEEE_FLOAT, 2, 48000, 48000 * 8, 8, 32, 0};
    check(player->Initialize(AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                            1000000, 0, &playbackFormat, nullptr), "Initialize silent playback");
    ComPtr<IAudioRenderClient> render;
    check(player->GetService(IID_PPV_ARGS(&render)), "Get silent render buffers");
    UINT32 capacity = 0;
    check(player->GetBufferSize(&capacity), "Get render capacity");
    check(player->Start(), "Start silent playback");
    for (int i = 0; i < 30; ++i) {
        UINT32 padding = 0;
        check(player->GetCurrentPadding(&padding), "Get render padding");
        if (padding < capacity) {
            BYTE *data = nullptr;
            check(render->GetBuffer(capacity - padding, &data), "Get silent buffer");
            std::memset(data, 0, size_t(capacity - padding) * 8);
            check(render->ReleaseBuffer(capacity - padding, 0), "Submit silent buffer");
        }
        Sleep(10);
    }
    player->Stop();
    require(pcSamples > 0, "Loopback must deliver actual audio packets when the output is active.");
    for (const auto &device : youcam::Microphone::devices()) {
        std::atomic<size_t> samples{0};
        youcam::Microphone mic;
        mic.samples = [&](auto packet, int64_t timestamp) {
            require(timestamp > 0 && packet.size() % 2 == 0, "Invalid converted microphone packet.");
            samples += packet.size();
        };
        mic.start(device.id, false, true);
        format = mic.format();
        Sleep(150);
        mic.shutdown();
        require(mic.error().empty(), mic.error().c_str());
        require(format.rate == 48000 && format.channels == 2 && samples > 0,
                "Microphone conversion must deliver stereo 48 kHz samples.");
        std::cout << "PASS: converted microphone " << narrow(device.name) << '\n';
    }
    pc.shutdown();
    require(pc.error().empty(), pc.error().c_str());
    std::cout << "PASS: default PC loopback delivered " << pcSamples << " samples; shutdown clean. No audio files saved.\n";
}
template<class T> T field(const std::vector<char> &bytes, size_t offset) {
    T v;
    require(offset + sizeof(v) <= bytes.size(), "WAV is truncated.");
    std::memcpy(&v, bytes.data() + offset, sizeof(v));
    return v;
}
std::vector<char> read(const std::filesystem::path &path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}
void masterTest(const std::filesystem::path &path) {
    const AudioFormat format{48000, 4, 0x33};
    WaveMaster master;
    master.open(path, format);
    // Separate channels, sub-16-bit detail, and values above digital full scale.
    const std::vector<float> first{1.25f, -1.125f, 1.0f / 8388608, .1234567f,
                                   -.25f, .5f, -.3333333f, .7654321f};
    master.append(first, 1000000); // 100 ms real microphone startup delay.
    master.append({.75f, .625f, .125f, -.125f}, 1000625); // Frame 4803; one-frame gap.
    master.finish(2000000);
    auto bytes = read(path);
    require(bytes.size() == 116 + 9600 * 4 * 4, "WAV duration does not match video.");
    require(field<uint16_t>(bytes, 58) == 4 && field<uint32_t>(bytes, 60) == 48000,
            "Native rate/channels were lost.");
    require(field<uint16_t>(bytes, 70) == 32, "WAV did not retain float32 precision.");
    for (size_t i = 0; i < 4800 * 4; ++i)
        require(field<float>(bytes, 116 + i * 4) == 0, "Startup silence missing.");
    for (size_t i = 0; i < first.size(); ++i)
        require(field<float>(bytes, 116 + (4800 * 4 + i) * 4) == first[i],
                "Float precision, gain headroom or channel isolation was lost.");
    require(field<float>(bytes, 116 + 4802 * 16) == .25f,
            "A sub-millisecond clock gap must interpolate, not insert a zero-sample click.");
    require(field<float>(bytes, 116 + 4803 * 16) == .75f, "Gap moved audio on the timeline.");
    require(field<float>(bytes, bytes.size() - 4) == 0, "End padding missing.");
    bool refused = false;
    try { WaveMaster duplicate; duplicate.open(path, format); } catch (...) { refused = true; }
    require(refused && read(path) == bytes, "Existing master was overwritten.");
    std::filesystem::remove(path);
    // Overlap trim, fractional 100ns timestamp rounding, and stop truncation.
    master.open(path, {44100, 2, 3});
    master.append({.1f, .2f, .3f, .4f, .5f, .6f}, 0);
    master.append({.5f, .6f, .7f, .8f}, 2 * 10000000 / 44100);
    master.finish(3 * 10000000 / 44100);
    bytes = read(path);
    require(bytes.size() == 116 + 3 * 8, "Stop failed to trim excess audio.");
    require(field<float>(bytes, 116 + 2 * 8) == .5f, "Overlap changed existing audio.");
    std::filesystem::remove(path);
    // Reproduce clock drift: continuous stereo DC arrives with one extra QPC
    // sample every packet. Old WAV writing creates a full-scale notch at each
    // boundary, while the original captured samples must remain bit-exact.
    master.open(path, {48000, 2, 3});
    for (int packet = 0; packet < 100; ++packet) {
        std::vector<float> constant(960);
        for (size_t i = 0; i < constant.size(); i += 2) { constant[i] = .75f; constant[i + 1] = -.5f; }
        master.append(constant, int64_t(packet) * 481 * 10000000 / 48000);
    }
    // A real 10 ms packet loss must still be silence, not a long interpolation.
    master.append({.25f, -.25f}, int64_t(48580) * 10000000 / 48000);
    master.finish();
    bytes = read(path);
    for (size_t frame = 0; frame < 48099; ++frame) {
        require(field<float>(bytes, 116 + frame * 8) == .75f &&
                field<float>(bytes, 120 + frame * 8) == -.5f,
                "WAV inserted clicks while following the capture clock.");
    }
    require(field<float>(bytes, 116 + 48300 * 8) == 0, "Real packet loss must remain a timed silence.");
    require(bytes.size() == 116 + 48581 * 8, "Gap repair changed WAV timing or sample count.");
}
void movieTest(const std::filesystem::path &path, AudioFormat format) {
    Movie movie;
    movie.start(path, 64, 48, true, format);
    Frame frame(64, 48);
    for (int i = 0; i < 3; ++i) {
        movie.video(frame, int64_t(i) * 10000000 / 30, 10000000 / 30);
        std::vector<float> sound(size_t(format.rate / 30) * format.channels);
        for (size_t j = 0; j < sound.size(); ++j)
            sound[j] = float(.1 * std::sin(double(j / format.channels) * .13));
        movie.audio(sound, int64_t(i) * 10000000 / 30);
    }
    movie.finish();
    auto bytes = read(wavePath(path));
    require(bytes.size() == 116 + size_t(format.rate / 10) * format.channels * 4,
            "Movie did not finalize a synchronized lossless master.");
    ComPtr<IMFSourceReader> reader;
    check(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader), "Read MP4 audio");
    ComPtr<IMFMediaType> type;
    check(reader->GetNativeMediaType(DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, &type), "Inspect AAC");
    UINT32 channels = 0, bitrate = 0;
    type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
    type->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &bitrate);
    require(channels == std::min<uint32_t>(2, format.channels), "MP4 compatibility channel count incorrect.");
    require(bitrate >= 20000, "MP4 AAC bitrate was not raised.");
}
}
int main(int argc, char **argv) {
    auto directory = std::filesystem::temp_directory_path() /
                      (L"YouCam-audio-" + std::to_wstring(GetCurrentProcessId()));
    try {
        Apartment apartment;
        if (argc > 1 && std::string(argv[1]) == "--devices") {
            captureDevices();
            return 0;
        }
        check(MFStartup(MF_VERSION), "Start multimedia");
        std::filesystem::create_directories(directory);
        packetClockTest();
        mixerTest();
        masterTest(directory / L"master.wav");
        int index = 0;
        for (auto format : {AudioFormat{48000, 1, 4}, AudioFormat{48000, 2, 3}, AudioFormat{48000, 4, 0x33},
                             AudioFormat{44100, 2, 3}, AudioFormat{96000, 2, 3}})
            movieTest(directory / (std::to_wstring(index++) + L".mp4"), format);
        auto existing = directory / L"0.mp4";
        auto original = read(existing);
        Frames frames;
        frames.put(Frame(64, 48));
        Recorder collision;
        collision.start({SourceKind::Camera}, &frames, false, existing);
        for (int i = 0; i < 200 && collision.state().phase == Phase::Starting; ++i) Sleep(10);
        collision.stop();
        require(!collision.state().error.empty() && collision.state().saved.empty() && read(existing) == original,
                "An unsuccessful recording must not overwrite or remove a previous MP4.");
        MFShutdown();
        std::filesystem::remove_all(directory);
        std::cout << "PASS: lossless precision, headroom, channels, timing, no overwrite, and MP4 compatibility.\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
        return 1;
    }
}
