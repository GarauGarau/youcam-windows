#include "audio.h"
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>
#include <ksmedia.h>
#include <cstring>

namespace youcam {
int64_t AudioPacketClock::place(std::vector<float> &samples, uint64_t position, int64_t qpc,
                                int64_t now, bool discontinuity) {
    const auto rate = format_.rate;
    const auto channels = format_.channels;
    const auto frames = int64_t(samples.size() / channels);
    auto ticks = [rate](int64_t n) { return (n * 10000000 + rate / 2) / rate; };
    const bool valid = qpc > 0 && qpc <= now && now - qpc < 30000000;
    auto start = origin_ + ticks(written_);
    const bool positionJump = valid && nextPosition_ && position != *nextPosition_;
    const bool firstDeviceTime = valid && !nextPosition_ && std::abs(qpc - start) > 10000;
    // A loopback endpoint can stop sending packets while playback is idle.
    const bool idleGap = valid && qpc - start > 500000 && now - lastArrival_ > 500000;
    if (origin_ < 0 || discontinuity || positionJump || firstDeviceTime || idleGap) {
        start = origin_ = valid ? qpc : now - ticks(frames);
        written_ = 0;
        driftFrames_ = 0;
        nextPosition_.reset();
    } else if (valid && frames >= 3) {
        // Adjacent device frames are continuous even when their individual QPC
        // readings wobble. Follow only sustained drift against the video clock.
        const double error = double(std::clamp<int64_t>(qpc - start, -100000, 100000)) * rate / 10000000;
        const double weight = std::min(1.0, double(frames) / (.25 * rate));
        driftFrames_ += weight * (error - driftFrames_);
        const double excess = std::abs(driftFrames_) - rate / 1000.0;
        if (excess > 0) {
            const auto adjustment = std::min<int64_t>(int64_t(std::ceil(excess)), std::max<int64_t>(1, frames / 100));
            const auto change = driftFrames_ > 0 ? adjustment : -adjustment;
            const auto length = frames + change;
            // Distribute the correction inside this packet. Preserve its edges
            // so that no syllable acquires a step at the next packet boundary.
            std::vector<float> aligned(size_t(length) * channels);
            for (int64_t i = 0; i < length; ++i) {
                const auto numerator = i * (frames - 1);
                const auto left = numerator / (length - 1);
                const auto right = std::min(left + 1, frames - 1);
                const auto fraction = double(numerator % (length - 1)) / (length - 1);
                for (uint16_t ch = 0; ch < channels; ++ch) {
                    const double a = samples[size_t(left) * channels + ch];
                    aligned[size_t(i) * channels + ch] = float(a + fraction * (samples[size_t(right) * channels + ch] - a));
                }
            }
            samples.swap(aligned);
            driftFrames_ -= change;
        }
    }
    if (valid) nextPosition_ = position + frames;
    else if (nextPosition_) *nextPosition_ += frames;
    written_ += samples.size() / channels;
    lastArrival_ = now;
    return start;
}

std::vector<Device> Microphone::devices() {
    ComPtr<IMMDeviceEnumerator> enumerator;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)),
          "Create microphone enumerator");
    ComPtr<IMMDeviceCollection> collection;
    check(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection), "List microphones");
    UINT count = 0;
    collection->GetCount(&count);
    std::vector<Device> result;
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        check(collection->Item(i, &device), "Read microphone");
        LPWSTR id = nullptr;
        check(device->GetId(&id), "Read microphone ID");
        Device info{id, L"Microphone"};
        CoTaskMemFree(id);
        ComPtr<IPropertyStore> properties;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &properties))) {
            PROPVARIANT value;
            PropVariantInit(&value);
            if (SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR)
                info.name = value.pwszVal;
            PropVariantClear(&value);
        }
        result.push_back(std::move(info));
    }
    return result;
}
void Microphone::start(const std::wstring &id, bool loopback, bool stereo) {
    shutdown();
    {
        std::lock_guard lock(mutex_);
        error_.clear();
        started_ = false;
        raw_ = false;
    }
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent_)
        throw std::runtime_error("Cannot create microphone event.");
    thread_ = std::thread([this, id, loopback, stereo] { read(id, loopback, stereo); });
}
void Microphone::read(std::wstring id, bool loopback, bool stereo) {
    HANDLE available = nullptr;
    try {
        Apartment apartment;
        ComPtr<IMMDeviceEnumerator> enumerator;
        check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)),
              "Create audio enumerator");
        ComPtr<IMMDevice> device;
        if (id.empty())
            check(enumerator->GetDefaultAudioEndpoint(loopback ? eRender : eCapture,
                                                      loopback ? eConsole : eCommunications, &device),
                  loopback ? "Open default PC audio output" : "Open default microphone");
        else
            check(enumerator->GetDevice(id.c_str(), &device), "Open selected microphone");
        ComPtr<IAudioClient> client;
        check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client), "Activate audio capture");
        // RAW bypasses optional Windows speech processing (AEC, AGC, denoising).
        // Unsupported endpoints retain their normal shared mode; never take
        // exclusive ownership or change the user's global device settings.
        ComPtr<IAudioClient2> client2;
        bool raw = false;
        if (!loopback && SUCCEEDED(client.As(&client2))) {
            AudioClientProperties properties{sizeof(AudioClientProperties), FALSE,
                                              AudioCategory_Media, AUDCLNT_STREAMOPTIONS_RAW};
            raw = SUCCEEDED(client2->SetClientProperties(&properties));
            if (!raw) {
                properties.Options = AUDCLNT_STREAMOPTIONS_NONE;
                check(client2->SetClientProperties(&properties), "Configure microphone stream");
            }
        }
        WAVEFORMATEX *allocated = nullptr;
        check(client->GetMixFormat(&allocated), "Read native microphone format");
        std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> owner(allocated, CoTaskMemFree);
        WAVEFORMATEX converted{WAVE_FORMAT_IEEE_FLOAT, 2, 48000, 48000 * 8, 8, 32, 0};
        if (stereo) allocated = &converted;
        const auto &format = *allocated;
        GUID subtype = format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
                                                                 : KSDATAFORMAT_SUBTYPE_PCM;
        uint32_t mask = format.nChannels == 1 ? 4 : format.nChannels == 2 ? 3 : 0;
        if (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE && format.cbSize >= 22) {
            auto ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(allocated);
            subtype = ext->SubFormat;
            mask = ext->dwChannelMask;
        } else if (format.wFormatTag != WAVE_FORMAT_PCM && format.wFormatTag != WAVE_FORMAT_IEEE_FLOAT)
            throw std::runtime_error("Unsupported microphone sample format.");
        const bool floating = subtype == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        if ((!floating && subtype != KSDATAFORMAT_SUBTYPE_PCM) ||
            (floating && format.wBitsPerSample != 32) ||
            (!floating && format.wBitsPerSample != 16 && format.wBitsPerSample != 24 && format.wBitsPerSample != 32) ||
            !format.nChannels || !format.nSamplesPerSec ||
            format.nBlockAlign != format.nChannels * format.wBitsPerSample / 8)
            throw std::runtime_error("Unsupported native microphone format.");
        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        if (loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
        if (stereo) flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags,
                                  1000000, 0, allocated, nullptr), "Open audio capture stream");
        available = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!available)
            throw std::runtime_error("Cannot create audio buffer event.");
        check(client->SetEventHandle(available), "Set microphone notification");
        ComPtr<IAudioCaptureClient> capture;
        check(client->GetService(IID_PPV_ARGS(&capture)), "Open microphone buffers");
        check(client->Start(), "Start microphone");
        {
            std::lock_guard lock(mutex_);
            format_ = {format.nSamplesPerSec, format.nChannels, mask};
            raw_ = raw;
            started_ = true;
        }
        ready_.notify_all();
        AudioPacketClock captureClock({format.nSamplesPerSec, format.nChannels, mask});
        HANDLE events[] = {stopEvent_, available};
        while (WaitForMultipleObjects(2, events, FALSE, 1000) != WAIT_OBJECT_0) {
            UINT32 packet = 0;
            check(capture->GetNextPacketSize(&packet), "Poll microphone");
            while (packet) {
                BYTE *data = nullptr;
                UINT32 count = 0;
                DWORD status = 0;
                UINT64 position = 0, timestamp = 0;
                check(capture->GetBuffer(&data, &count, &status, &position, &timestamp),
                      "Read microphone samples");
                if (!count) break; // The endpoint can report an empty packet after polling.
                const auto now = clock100ns();
                std::vector<float> output(size_t(count) * format.nChannels, 0);
                float maximum = 0;
                double gain = std::pow(10.0, gainDB.load() / 20.0);
                if (!(status & AUDCLNT_BUFFERFLAGS_SILENT)) {
                    for (size_t i = 0; i < output.size(); ++i) {
                        const BYTE *p = data + i * (format.wBitsPerSample / 8);
                        double value = 0;
                        if (floating) {
                            float v;
                            std::memcpy(&v, p, 4);
                            value = std::isfinite(v) ? v : 0;
                        } else if (format.wBitsPerSample == 16) {
                            int16_t v;
                            std::memcpy(&v, p, 2);
                            value = v / 32768.0;
                        } else if (format.wBitsPerSample == 24) {
                            int32_t v = int32_t(p[0]) | int32_t(p[1]) << 8 | int32_t(p[2]) << 16;
                            if (v & 0x800000) v -= 0x1000000;
                            value = v / 8388608.0;
                        } else {
                            int32_t v;
                            std::memcpy(&v, p, 4);
                            value = v / 2147483648.0;
                        }
                        value *= gain;
                        maximum = std::max(maximum, float(std::abs(value)));
                        output[i] = float(value);
                    }
                }
                check(capture->ReleaseBuffer(count), "Release microphone samples");
                peak = maximum;
                if (samples) {
                    const auto captured = captureClock.place(output, position,
                        status & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR ? 0 : int64_t(timestamp),
                        now, (status & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0);
                    samples(std::move(output), captured);
                }
                check(capture->GetNextPacketSize(&packet), "Poll microphone samples");
            }
        }
        client->Stop();
    } catch (const std::exception &error) {
        std::lock_guard lock(mutex_);
        error_ = error.what();
        ready_.notify_all();
    }
    if (available)
        CloseHandle(available);
    peak = 0;
}
AudioFormat Microphone::format() {
    std::unique_lock lock(mutex_);
    if (!ready_.wait_for(lock, std::chrono::seconds(3), [this] { return started_ || !error_.empty(); }))
        throw std::runtime_error("The microphone did not start. Check the audio input.");
    if (!error_.empty()) throw std::runtime_error(error_);
    return format_;
}
void Microphone::shutdown() {
    if (stopEvent_)
        SetEvent(stopEvent_);
    if (thread_.joinable())
        thread_.join();
    if (stopEvent_)
        CloseHandle(stopEvent_);
    stopEvent_ = nullptr;
    peak = 0;
}
} // namespace youcam
