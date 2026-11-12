#pragma once
#include "core.h"
#include <array>
#include <deque>

namespace youcam {
// Both capture clients use Windows' sample-rate/channel conversion before this
// buffer. Mix by capture timestamp, never by callback arrival order. Only the
// recording worker accesses this buffer; a silent loopback need not send packets.
class AudioMixBuffer {
    std::deque<float> pending_;
    int64_t cursor_ = 0;
    std::array<int64_t, 2> ends_{};
    std::array<std::array<float, 2>, 2> last_{};
    float gain_;
    static int64_t frameAt(int64_t time) { return (time * 48000 + 5000000) / 10000000; }
  public:
    explicit AudioMixBuffer(bool microphone) : gain_(microphone ? .5f : 1.f) {}
    int64_t timestamp() const { return cursor_ * 10000000 / 48000; }
    void append(const std::vector<float> &samples, int64_t timestamp, bool system) {
        if (timestamp < 0 || samples.size() % 2)
            throw std::runtime_error("Invalid stereo mixing packet.");
        if (samples.empty()) return;
        const int input = system ? 1 : 0;
        const int64_t start = frameAt(timestamp), end = start + int64_t(samples.size() / 2);
        const int64_t first = std::max({start, cursor_, ends_[input]});
        if (end <= first) return;
        if (end - cursor_ > 48000 * 5)
            throw std::runtime_error("Audio mixing cannot keep up with the recording.");
        pending_.resize(std::max(pending_.size(), size_t(end - cursor_) * 2), 0);
        // Repair only sub-ms clock gaps, as in the native microphone WAV path.
        const auto gap = start - ends_[input];
        if (ends_[input] > 0 && gap > 0 && gap < 48) {
            for (auto frame = std::max(ends_[input], cursor_); frame < start; ++frame)
                for (int channel = 0; channel < 2; ++channel) {
                    const double fraction = double(frame - ends_[input] + 1) / double(gap + 1);
                    pending_[size_t(frame - cursor_) * 2 + channel] += gain_ * float(
                        last_[input][channel] + (double(samples[channel]) - last_[input][channel]) * fraction);
                }
        }
        for (auto frame = first; frame < end; ++frame)
            for (int channel = 0; channel < 2; ++channel)
                pending_[size_t(frame - cursor_) * 2 + channel] +=
                    gain_ * samples[size_t(frame - start) * 2 + channel];
        ends_[input] = end;
        last_[input] = {samples[samples.size() - 2], samples.back()};
    }
    // Drain at most 100 ms per call to bound allocations after long pauses.
    std::vector<float> take(int64_t until) {
        const auto frames = std::clamp<int64_t>(frameAt(std::max<int64_t>(0, until)) - cursor_, 0, 4800);
        std::vector<float> result(size_t(frames) * 2, 0);
        const auto count = std::min(result.size(), pending_.size());
        std::copy_n(pending_.begin(), count, result.begin());
        pending_.erase(pending_.begin(), pending_.begin() + count);
        cursor_ += frames;
        return result;
    }
};
} // namespace youcam
