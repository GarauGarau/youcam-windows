#include "camera.h"
#include <cstring>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
namespace youcam {
namespace {
bool cameraControl(IKsControl *control, ULONG id, ULONG operation, KSPROPERTY_CAMERACONTROL_S &value) {
    value.Property = {PROPSETID_VIDCAP_CAMERACONTROL, id, operation};
    ULONG bytes = 0;
    return SUCCEEDED(control->KsProperty(&value.Property, sizeof(value), &value, sizeof(value), &bytes));
}
// Auto exposure can trade 30 fps for very long exposures. Keep automatic
// exposure/gain, but ask for constant cadence while this stream is open.
bool exposurePriority(IMFMediaSource *source, bool restore) {
    ComPtr<IKsControl> control;
    KSPROPERTY_CAMERACONTROL_S value{};
    if (FAILED(source->QueryInterface(IID_PPV_ARGS(&control))))
        return false;
    if (!restore && (!cameraControl(control.Get(), KSPROPERTY_CAMERACONTROL_EXPOSURE, KSPROPERTY_TYPE_GET, value) ||
                     !(value.Flags & KSPROPERTY_CAMERACONTROL_FLAGS_AUTO)))
        return false;
    if (!cameraControl(control.Get(), KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY, KSPROPERTY_TYPE_GET, value) ||
        value.Value != (restore ? 0 : 1))
        return false;
    value.Value = restore ? 1 : 0;
    return cameraControl(control.Get(), KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY, KSPROPERTY_TYPE_SET, value);
}
std::wstring attributeString(IMFAttributes *attributes, REFGUID key) {
    WCHAR *text = nullptr;
    UINT32 length = 0;
    check(attributes->GetAllocatedString(key, &text, &length), "Read camera name");
    std::wstring result(text, length);
    CoTaskMemFree(text);
    return result;
}
struct Activations {
    IMFActivate **items = nullptr;
    UINT32 count = 0;
    Activations() {
        ComPtr<IMFAttributes> config;
        check(MFCreateAttributes(&config, 1), "Create camera attributes");
        check(config->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                              MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID),
              "Set camera source");
        check(MFEnumDeviceSources(config.Get(), &items, &count), "List cameras");
    }
    ~Activations() {
        for (UINT32 i = 0; i < count; ++i)
            items[i]->Release();
        CoTaskMemFree(items);
    }
};
} // namespace
std::vector<Device> Camera::devices() {
    Activations list;
    std::vector<Device> result;
    for (UINT32 i = 0; i < list.count; ++i)
        result.push_back(
            {attributeString(list.items[i], MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK),
             attributeString(list.items[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME)});
    return result;
}
void Camera::start(const std::wstring &id) {
    shutdown();
    try {
        Activations list;
        for (UINT32 i = 0; i < list.count; ++i) {
            auto key =
                attributeString(list.items[i], MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK);
            if (key == id || (id.empty() && i == 0)) {
                name = attributeString(list.items[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
                check(list.items[i]->ActivateObject(IID_PPV_ARGS(&source_)), "Open camera");
                break;
            }
        }
        if (!source_)
            throw std::runtime_error(
                "No camera available. Connect a camera and allow desktop apps in Windows privacy settings.");
        ComPtr<IMFAttributes> config;
        check(MFCreateAttributes(&config, 3), "Create camera reader attributes");
        check(config->SetUINT32(MF_LOW_LATENCY, TRUE), "Enable low-latency camera capture");
        check(config->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE),
              "Enable camera hardware transforms");
        check(config->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE),
              "Enable camera color conversion");
        check(MFCreateSourceReaderFromMediaSource(source_.Get(), config.Get(), &reader_),
              "Create camera reader");
        struct Candidate {
            VideoMode mode;
            ComPtr<IMFMediaType> type;
        };
        std::vector<Candidate> candidates;
        for (DWORD i = 0;; ++i) {
            ComPtr<IMFMediaType> type;
            HRESULT hr = reader_->GetNativeMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), i, &type);
            if (hr == MF_E_NO_MORE_TYPES)
                break;
            check(hr, "Enumerate camera formats");
            VideoMode item;
            if (FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &item.width, &item.height)))
                continue;
            MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &item.rateNumerator, &item.rateDenominator);
            if (item.width && item.height && item.rateDenominator)
                candidates.push_back({item, type});
        }
        if (candidates.empty())
            throw std::runtime_error("The camera reports no video modes.");
        std::stable_sort(candidates.begin(), candidates.end(),
                         [](const auto &a, const auto &b) { return betterMode(a.mode, b.mode); });
        const auto maximum = candidates.front().mode.pixels();
        bool configured = false;
        HRESULT last = E_FAIL;
        // Try pixel formats only at the maximum resolution. A failed decoder or
        // USB mode must never quietly turn a 4K camera into a 720p recording.
        for (const auto &item : candidates) {
            if (item.mode.pixels() != maximum)
                break;
            last = reader_->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr,
                                                item.type.Get());
            if (FAILED(last))
                continue;
            ComPtr<IMFMediaType> output;
            check(MFCreateMediaType(&output), "Create camera output type");
            output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            MFSetAttributeSize(output.Get(), MF_MT_FRAME_SIZE, item.mode.width, item.mode.height);
            MFSetAttributeRatio(output.Get(), MF_MT_FRAME_RATE, item.mode.rateNumerator,
                                item.mode.rateDenominator);
            // Decode to NV12 and perform our own vectorized RGB conversion.
            // Keep RGB32 as a compatibility fallback for unusual camera modes.
            for (auto subtype : {MFVideoFormat_NV12, MFVideoFormat_RGB32}) {
                if (subtype == MFVideoFormat_NV12 && ((item.mode.width | item.mode.height) & 1))
                    continue;
                output->SetGUID(MF_MT_SUBTYPE, subtype);
                last = reader_->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr,
                                                    output.Get());
                if (SUCCEEDED(last)) break;
            }
            if (FAILED(last))
                continue;
            ComPtr<IMFMediaType> actual;
            check(reader_->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &actual),
                  "Verify camera format");
            UINT32 w = 0, h = 0;
            check(MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &w, &h),
                  "Read actual camera resolution");
            if (w != item.mode.width || h != item.mode.height)
                continue;
            // Check the device side too: a converter reporting a large output
            // is not evidence that the camera actually acquired that size.
            ComPtr<IMFMediaType> native;
            check(reader_->GetNativeMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                              DWORD(MF_SOURCE_READER_CURRENT_TYPE_INDEX), &native),
                  "Read negotiated camera mode");
            UINT32 nativeWidth = 0, nativeHeight = 0;
            check(MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &nativeWidth, &nativeHeight),
                  "Read native camera resolution");
            if (nativeWidth != w || nativeHeight != h)
                continue;
            mode = item.mode;
            UINT32 rate = 0, denominator = 0;
            if (SUCCEEDED(MFGetAttributeRatio(native.Get(), MF_MT_FRAME_RATE, &rate, &denominator)) &&
                rate && denominator) {
                mode.rateNumerator = rate;
                mode.rateDenominator = denominator;
            }
            configured = true;
            break;
        }
        if (!configured) {
            std::string detail =
                "Cannot open the camera at its maximum resolution " +
                narrow(dimensions(candidates.front().mode.width, candidates.front().mode.height));
            check(FAILED(last) ? last : E_FAIL, detail.c_str());
        }
        restoreExposurePriority_ = exposurePriority(source_.Get(), false);
        stop_ = false;
        thread_ = std::thread([this] { read(); });
    } catch (const std::exception &error) {
        auto message = error.what();
        shutdown();
        frames.fail(message);
        throw;
    }
}
void Camera::read() {
    try {
        Apartment apartment;
        ComPtr<IMFMediaType> type;
        check(reader_->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &type),
              "Get camera pixel layout");
        GUID subtype{};
        check(type->GetGUID(MF_MT_SUBTYPE, &subtype), "Read camera pixel format");
        const bool nv12 = subtype == MFVideoFormat_NV12;
        bool bt709 = MFGetAttributeUINT32(type.Get(), MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601) ==
                     MFVideoTransferMatrix_BT709;
        bool fullRange = MFGetAttributeUINT32(type.Get(), MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235) ==
                         MFNominalRange_0_255;
        LONG defaultStride = LONG(MFGetAttributeUINT32(type.Get(), MF_MT_DEFAULT_STRIDE,
                                                       mode.width * (nv12 ? 1 : 4)));
        // Both Media Foundation buffer layouts use the same pixel conversion.
        // Callers normalize the row origin; a negative RGB stride stays valid.
        auto decode = [&](Frame &frame, const BYTE *top, LONG stride) {
            if (nv12)
                fromNV12(frame, top, size_t(stride), bt709, fullRange);
            else
                for (UINT32 y = 0; y < mode.height; ++y)
                    std::memcpy(&frame.bgra[size_t(y) * mode.width * 4], top + ptrdiff_t(y) * stride,
                                size_t(mode.width) * 4);
        };
        int64_t lastCapture = 0;
        CaptureBuffers buffers;
        while (!stop_) {
            DWORD flags = 0;
            LONGLONG timestamp = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = reader_->ReadSample(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &flags,
                                             &timestamp, &sample);
            if (stop_)
                break;
            check(hr, "Read camera frame");
            if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR))
                throw std::runtime_error("The camera was disconnected.");
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                // Some drivers announce the negotiated type with the first
                // frame. Accept that notification only at the chosen size.
                ComPtr<IMFMediaType> actual;
                check(reader_->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &actual),
                      "Verify changed camera format");
                UINT32 width = 0, height = 0;
                GUID changedSubtype{};
                MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &width, &height);
                actual->GetGUID(MF_MT_SUBTYPE, &changedSubtype);
                if (width != mode.width || height != mode.height || changedSubtype != subtype)
                    throw std::runtime_error(
                        "Camera format changed; reopen the camera to preserve full resolution.");
                defaultStride =
                    LONG(MFGetAttributeUINT32(actual.Get(), MF_MT_DEFAULT_STRIDE, mode.width * (nv12 ? 1 : 4)));
                bt709 = MFGetAttributeUINT32(actual.Get(), MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601) ==
                        MFVideoTransferMatrix_BT709;
                fullRange = MFGetAttributeUINT32(actual.Get(), MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235) ==
                            MFNominalRange_0_255;
            }
            if (!sample)
                continue;
            ComPtr<IMFMediaBuffer> buffer;
            check(sample->ConvertToContiguousBuffer(&buffer), "Read camera pixels");
            auto frame = buffers.acquire(mode.width, mode.height);
            UINT64 deviceTime = 0;
            const auto now = clock100ns();
            // Drivers occasionally return stream-relative or stale timestamps.
            // Only use a device timestamp on the same QPC timeline as WASAPI.
            const bool validTime = SUCCEEDED(sample->GetUINT64(MFSampleExtension_DeviceTimestamp, &deviceTime)) &&
                                   deviceTime > UINT64(lastCapture) && deviceTime <= UINT64(now) &&
                                   now - int64_t(deviceTime) < 30000000;
            deviceTimestamps = validTime;
            frame->capturedAt = lastCapture = validTime ? int64_t(deviceTime) : now;
            ComPtr<IMF2DBuffer> twoDimensional;
            BYTE *pixels = nullptr;
            LONG stride = defaultStride;
            const auto rowBytes = mode.width * (nv12 ? 1u : 4u);
            const auto rows = mode.height + (nv12 ? mode.height / 2 : 0);
            auto validStride = [&](LONG pitch) {
                return (pitch >= 0 || !nv12) && std::abs(int64_t(pitch)) >= rowBytes;
            };
            if (SUCCEEDED(buffer.As(&twoDimensional))) {
                ComPtr<IMF2DBuffer2> sized;
                BYTE *begin = nullptr;
                DWORD length = 0;
                if (SUCCEEDED(twoDimensional.As(&sized)))
                    check(sized->Lock2DSize(MF2DBuffer_LockFlags_Read, &pixels, &stride, &begin, &length),
                          "Lock camera image for reading");
                else
                    check(twoDimensional->Lock2D(&pixels, &stride), "Lock camera image");
                bool fits = validStride(stride);
                if (sized) {
                    const auto offset = uintptr_t(pixels) - uintptr_t(begin);
                    const auto distance = uint64_t(std::abs(int64_t(stride))) * (rows - 1);
                    fits = fits && offset <= length && rowBytes <= length - offset &&
                           distance <= (stride < 0 ? offset : length - offset - rowBytes);
                }
                if (!fits) {
                    twoDimensional->Unlock2D();
                    throw std::runtime_error("Invalid camera image layout.");
                }
                decode(*frame, pixels, stride);
                twoDimensional->Unlock2D();
            } else {
                DWORD length = 0;
                check(buffer->Lock(&pixels, nullptr, &length), "Lock camera buffer");
                auto pitch = uint64_t(std::abs(int64_t(stride)));
                if (!validStride(stride) || pitch * (rows - 1) + rowBytes > length) {
                    buffer->Unlock();
                    throw std::runtime_error("Incomplete full-resolution camera frame.");
                }
                BYTE *top = stride < 0 ? pixels + (mode.height - 1) * pitch : pixels;
                decode(*frame, top, stride);
                buffer->Unlock();
            }
            frames.put(std::move(frame));
            if (onFrame) onFrame();
        }
    } catch (const std::exception &error) {
        if (!stop_)
            frames.fail(error.what());
    }
}
void Camera::shutdown() {
    stop_ = true;
    // Cancel ReadSample before stopping the source. Some camera drivers never
    // complete a pending read after source shutdown, leaving join (and the UI)
    // blocked forever when switching devices or closing the application.
    if (reader_)
        reader_->Flush(DWORD(MF_SOURCE_READER_ALL_STREAMS));
    if (thread_.joinable())
        thread_.join();
    if (source_ && restoreExposurePriority_)
        exposurePriority(source_.Get(), true);
    restoreExposurePriority_ = false;
    if (source_)
        source_->Shutdown();
    reader_.Reset();
    source_.Reset();
    mode = {};
    deviceTimestamps = false;
    frames.clear();
}
} // namespace youcam
