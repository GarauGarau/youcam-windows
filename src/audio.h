#pragma once
#include "wave.h"
#include <optional>
namespace youcam {
class AudioPacketClock {
    AudioFormat format_;
    int64_t origin_ = -1, written_ = 0, lastArrival_ = 0;
    std::optional<uint64_t> nextPosition_;
    double driftFrames_ = 0;
  public:
    explicit AudioPacketClock(AudioFormat format) : format_(format) {}
    int64_t place(std::vector<float> &samples, uint64_t position, int64_t qpc,
                  int64_t now, bool discontinuity);
};

class Microphone {
    std::thread thread_;
    HANDLE stopEvent_ = nullptr;
    mutable std::mutex mutex_;
    std::string error_;
    std::condition_variable ready_;
    bool started_ = false;
    AudioFormat format_;
    bool raw_ = false;
    void read(std::wstring id, bool loopback, bool stereo);

  public:
    std::atomic<float> peak{0};
    std::atomic<float> gainDB{0};
    std::function<void(std::vector<float>, int64_t)> samples;
    ~Microphone() {
        shutdown();
    }
    static std::vector<Device> devices();
    // Stereo requests Windows' high-quality conversion to 48 kHz float for mixing.
    // The default microphone path continues to capture its native format.
    void start(const std::wstring &id, bool loopback = false, bool stereo = false);
    void shutdown();
    AudioFormat format();
    bool raw() const { std::lock_guard lock(mutex_); return raw_; }
    std::string error() const {
        std::lock_guard lock(mutex_);
        return error_;
    }
};
} // namespace youcam
