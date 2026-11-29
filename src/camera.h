#pragma once
#include "common.h"
namespace youcam {
class Camera {
    ComPtr<IMFMediaSource> source_;
    ComPtr<IMFSourceReader> reader_;
    std::thread thread_;
    std::atomic<bool> stop_{true};
    bool restoreExposurePriority_ = false;
    void read();

  public:
    Frames frames;
    VideoMode mode;
    std::wstring name;
    std::atomic<bool> deviceTimestamps{false};
    // Set before starting capture. Called on the producer thread after publication.
    std::function<void()> onFrame;
    ~Camera() {
        shutdown();
    }
    static std::vector<Device> devices();
    void start(const std::wstring &id);
    void shutdown();
};
} // namespace youcam
