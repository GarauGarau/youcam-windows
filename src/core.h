#pragma once
#include <algorithm>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <vector>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace youcam {
struct VideoMode {
    uint32_t width = 0, height = 0, rateNumerator = 30, rateDenominator = 1;
    uint64_t pixels() const {
        return uint64_t(width) * height;
    }
};
inline bool betterMode(const VideoMode &a, const VideoMode &b) {
    if (a.pixels() != b.pixels())
        return a.pixels() > b.pixels();
    return uint64_t(a.rateNumerator) * b.rateDenominator > uint64_t(b.rateNumerator) * a.rateDenominator;
}
inline VideoMode maximumMode(const std::vector<VideoMode> &modes) {
    VideoMode best;
    for (const auto &mode : modes)
        if (mode.width && mode.height && mode.rateDenominator && betterMode(mode, best))
            best = mode;
    if (!best.pixels())
        throw std::runtime_error("No camera video formats are available.");
    return best;
}
inline uint32_t evenExtent(uint32_t value) {
    if (!value || value > 32768)
        throw std::runtime_error("Unsupported frame size.");
    // Pad odd dimensions. Cropping would discard a row or column of source pixels.
    return (value + 1u) & ~1u;
}
struct Frame {
    uint32_t width = 0, height = 0;
    // Capture time on the system QPC clock, in 100 ns units (not delivery time).
    int64_t capturedAt = 0;
    std::vector<uint8_t> bgra;
    Frame() = default;
    Frame(uint32_t w, uint32_t h) : width(w), height(h) {
        if (!w || !h || w > 32768 || h > 32768 || uint64_t(w) * h > 268435456)
            throw std::runtime_error("Unsupported frame size.");
        bgra.resize(size_t(w) * h * 4);
    }
};
struct Crop {
    double left = 0, top = 0, right = 1, bottom = 1;
    bool full() const { return left == 0 && top == 0 && right == 1 && bottom == 1; }
    bool operator==(const Crop &) const = default;
};
struct CameraOverlay {
    bool enabled = false;
    int shape = 0;
    bool mirror = true;
    Crop crop;
    // Position in the available travel area, independent of desktop coordinates.
    double x = 1, y = 1, size = .24;
    // Screen/region capture uses the floating preview's physical placement.
    // Signed coordinates allow the card to cross a monitor/region edge.
    bool absolute = false;
    int left = 0, top = 0, width = 0, height = 0;
    bool operator==(const CameraOverlay &) const = default;
};
inline Crop validCrop(Crop c) {
    if (!std::isfinite(c.left) || !std::isfinite(c.top) || !std::isfinite(c.right) ||
        !std::isfinite(c.bottom) || c.right <= c.left || c.bottom <= c.top)
        return {};
    c.left = std::clamp(c.left, 0.0, 0.98);
    c.top = std::clamp(c.top, 0.0, 0.98);
    c.right = std::clamp(c.right, c.left + 0.02, 1.0);
    c.bottom = std::clamp(c.bottom, c.top + 0.02, 1.0);
    return c;
}
inline Crop mirroredCrop(Crop c) { return {1 - c.right, c.top, 1 - c.left, c.bottom}; }
struct PixelCrop { uint32_t x, y, width, height; };
inline PixelCrop cropPixels(uint32_t width, uint32_t height, Crop crop) {
    crop = validCrop(crop);
    uint32_t x = std::min(width - 1, uint32_t(std::lround(crop.left * width))),
             y = std::min(height - 1, uint32_t(std::lround(crop.top * height)));
    uint32_t right = std::clamp(uint32_t(std::lround(crop.right * width)), x + 1, width),
             bottom = std::clamp(uint32_t(std::lround(crop.bottom * height)), y + 1, height);
    return {x, y, right - x, bottom - y};
}
inline Frame cropFrame(const Frame &input, Crop crop) {
    auto r = cropPixels(input.width, input.height, crop);
    Frame out(r.width, r.height);
    out.capturedAt = input.capturedAt;
    for (uint32_t y = 0; y < r.height; ++y)
        std::copy_n(&input.bgra[(size_t(y + r.y) * input.width + r.x) * 4], size_t(r.width) * 4,
                    &out.bgra[size_t(y) * r.width * 4]);
    return out;
}
// A landscape stream from a physically turned camera needs a quarter turn.
// Drivers already supplying portrait pixels keep their native orientation.
inline int portraitTurns(uint32_t width, uint32_t height, bool reverse = false) {
    return (width > height ? 1 : 0) + (reverse ? 2 : 0);
}
inline Frame rotateFrame(const Frame &input, int turns) {
    turns = ((turns % 4) + 4) % 4;
    if (!turns) return input;
    Frame out(turns % 2 ? input.height : input.width, turns % 2 ? input.width : input.height);
    out.capturedAt = input.capturedAt;
    // Tile the transpose to keep both source and destination rows in cache.
    for (uint32_t by = 0; by < input.height; by += 32)
        for (uint32_t bx = 0; bx < input.width; bx += 32)
            for (uint32_t y = by; y < std::min(by + 32, input.height); ++y)
                for (uint32_t x = bx; x < std::min(bx + 32, input.width); ++x) {
                    uint32_t dx = turns == 1 ? input.height - 1 - y : turns == 2 ? input.width - 1 - x : y;
                    uint32_t dy = turns == 1 ? x : turns == 2 ? input.height - 1 - y : input.width - 1 - x;
                    std::copy_n(&input.bgra[(size_t(y) * input.width + x) * 4], 4,
                                &out.bgra[(size_t(dy) * out.width + dx) * 4]);
                }
    return out;
}
// Fit is used only for a resized window. Screen and camera recordings retain
// every source pixel; an odd edge is duplicated to satisfy 4:2:0 encoders.
inline Frame fitFrame(const Frame &input, uint32_t width, uint32_t height, bool mirror = false) {
    Frame out(width, height);
    out.capturedAt = input.capturedAt;
    if (width >= input.width && height >= input.height && width - input.width <= 1 &&
        height - input.height <= 1) {
        for (uint32_t y = 0; y < height; ++y) {
            auto sy = std::min(y, input.height - 1);
            if (!mirror) {
                const auto row = input.bgra.data() + size_t(sy) * input.width * 4;
                auto destination = out.bgra.data() + size_t(y) * width * 4;
                std::copy_n(row, size_t(input.width) * 4, destination);
                if (width > input.width)
                    std::copy_n(row + size_t(input.width - 1) * 4, 4,
                                destination + size_t(input.width) * 4);
                continue;
            }
            for (uint32_t x = 0; x < width; ++x) {
                auto sx = std::min(x, input.width - 1);
                sx = input.width - 1 - sx;
                std::copy_n(&input.bgra[(size_t(sy) * input.width + sx) * 4], 4,
                            &out.bgra[(size_t(y) * width + x) * 4]);
            }
        }
        return out;
    }
    double scale = std::min(double(width) / input.width, double(height) / input.height);
    auto dw = std::max(1u, uint32_t(input.width * scale));
    auto dh = std::max(1u, uint32_t(input.height * scale));
    uint32_t ox = (width - dw) / 2, oy = (height - dh) / 2;
    for (uint32_t y = 0; y < dh; ++y) {
        auto sy = std::min(input.height - 1, uint32_t(uint64_t(y) * input.height / dh));
        for (uint32_t x = 0; x < dw; ++x) {
            auto sx = std::min(input.width - 1, uint32_t(uint64_t(x) * input.width / dw));
            if (mirror)
                sx = input.width - 1 - sx;
            std::copy_n(&input.bgra[(size_t(sy) * input.width + sx) * 4], 4,
                        &out.bgra[(size_t(y + oy) * width + x + ox) * 4]);
        }
    }
    return out;
}
// Convert decoded camera NV12 directly. The Source Reader's basic RGB converter
// is too slow for live 4K on some machines. SSE2 is part of the x64 baseline.
inline void fromNV12(Frame &out, const uint8_t *pixels, size_t stride,
                     bool bt709 = false, bool fullRange = false) {
    if ((out.width | out.height) & 1 || stride < out.width)
        throw std::runtime_error("Invalid camera NV12 layout.");
    const int cy = fullRange ? 256 : 298, offset = fullRange ? 0 : 16;
    const int cr = bt709 ? (fullRange ? 403 : 459) : (fullRange ? 359 : 409);
    const int cb = bt709 ? (fullRange ? 475 : 541) : (fullRange ? 454 : 516);
    const int gu = bt709 ? (fullRange ? -48 : -55) : (fullRange ? -88 : -100);
    const int gv = bt709 ? (fullRange ? -120 : -136) : (fullRange ? -183 : -208);
    for (uint32_t y = 0; y < out.height; ++y) {
        const auto luma = pixels + size_t(y) * stride;
        const auto chroma = pixels + size_t(out.height + y / 2) * stride;
        auto destination = out.bgra.data() + size_t(y) * out.width * 4;
        uint32_t x = 0;
#if defined(_M_X64) || defined(__SSE2__)
        const auto zero = _mm_setzero_si128();
        auto pair = [](int a, int b) { return _mm_set1_epi32(int(uint32_t(uint16_t(a)) | (uint32_t(uint16_t(b)) << 16))); };
        for (; x + 8 <= out.width; x += 8) {
            auto yy = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64(
                reinterpret_cast<const __m128i *>(luma + x)), zero), _mm_set1_epi16(short(offset)));
            auto uv = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64(
                reinterpret_cast<const __m128i *>(chroma + x)), zero), _mm_set1_epi16(128));
            auto u = _mm_shufflehi_epi16(_mm_shufflelo_epi16(uv, _MM_SHUFFLE(2, 2, 0, 0)), _MM_SHUFFLE(2, 2, 0, 0));
            auto v = _mm_shufflehi_epi16(_mm_shufflelo_epi16(uv, _MM_SHUFFLE(3, 3, 1, 1)), _MM_SHUFFLE(3, 3, 1, 1));
            auto channel = [&](int uc, int vc) {
                auto low = _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(yy, u), pair(cy, uc)),
                                         _mm_madd_epi16(_mm_unpacklo_epi16(v, zero), pair(vc, 0)));
                auto high = _mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(yy, u), pair(cy, uc)),
                                          _mm_madd_epi16(_mm_unpackhi_epi16(v, zero), pair(vc, 0)));
                low = _mm_srai_epi32(_mm_add_epi32(low, _mm_set1_epi32(128)), 8);
                high = _mm_srai_epi32(_mm_add_epi32(high, _mm_set1_epi32(128)), 8);
                return _mm_packus_epi16(_mm_packs_epi32(low, high), zero);
            };
            auto bg = _mm_unpacklo_epi8(channel(cb, 0), channel(gu, gv));
            auto ra = _mm_unpacklo_epi8(channel(0, cr), _mm_set1_epi8(-1));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(destination + size_t(x) * 4), _mm_unpacklo_epi16(bg, ra));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(destination + size_t(x) * 4 + 16), _mm_unpackhi_epi16(bg, ra));
        }
#endif
        for (; x < out.width; ++x) {
            int yy = int(luma[x]) - offset, u = int(chroma[x & ~1u]) - 128,
                v = int(chroma[(x & ~1u) + 1]) - 128;
            auto p = destination + size_t(x) * 4;
            p[0] = uint8_t(std::clamp((cy * yy + cb * u + 128) >> 8, 0, 255));
            p[1] = uint8_t(std::clamp((cy * yy + gu * u + gv * v + 128) >> 8, 0, 255));
            p[2] = uint8_t(std::clamp((cy * yy + cr * v + 128) >> 8, 0, 255));
            p[3] = 255;
        }
    }
}
inline void toNV12(const Frame &frame, std::vector<uint8_t> &output) {
    const auto w = frame.width, h = frame.height;
    if ((w | h) & 1)
        throw std::runtime_error("NV12 requires even dimensions.");
    // Every byte is written below; retain storage across recording frames.
    output.resize(size_t(w) * h * 3 / 2);
    auto limit = [](int v) { return uint8_t(std::clamp(v, 0, 255)); };
    // Limited-range BT.709, matching the media type passed to Media Foundation.
    for (uint32_t y = 0; y < h; y += 2) {
        uint32_t x = 0;
#if defined(_M_X64) || defined(__SSE2__)
        auto pair = [](int low, int high) {
            return _mm_set1_epi32(int(uint32_t(uint16_t(low)) | (uint32_t(uint16_t(high)) << 16)));
        };
        auto dot = [&](const __m128i br, const __m128i green, int b, int r, int g, int offset) {
            auto sum = _mm_add_epi32(_mm_madd_epi16(br, pair(b, r)), _mm_madd_epi16(green, pair(g, 0)));
            return _mm_srli_epi32(_mm_add_epi32(sum, _mm_set1_epi32(128 + offset * 256)), 8);
        };
        auto pairSums = [](__m128i a, __m128i b) {
            auto sum = _mm_add_epi16(a, b);
            return _mm_add_epi16(sum, _mm_shuffle_epi32(sum, _MM_SHUFFLE(2, 3, 0, 1)));
        };
        auto averages = [](__m128i a, __m128i b) {
            // One 32-bit lane per horizontal pair, retaining both 16-bit channels.
            auto pairs = _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b),
                                                         _MM_SHUFFLE(2, 0, 2, 0)));
            return _mm_srli_epi16(_mm_add_epi16(pairs, _mm_set1_epi16(2)), 2);
        };
        for (; x + 8 <= w; x += 8) {
            const size_t pos = size_t(y) * w + x;
            __m128i brSums[2], greenSums[2];
            for (int half = 0; half < 2; ++half) {
                __m128i br[2], green[2];
                for (int row = 0; row < 2; ++row) {
                    const auto at = pos + size_t(row) * w + half * 4;
                    auto px = _mm_loadu_si128(reinterpret_cast<const __m128i *>(frame.bgra.data() + at * 4));
                    br[row] = _mm_and_si128(px, _mm_set1_epi32(0x00ff00ff));
                    green[row] = _mm_and_si128(_mm_srli_epi32(px, 8), _mm_set1_epi32(255));
                    auto yy = dot(br[row], green[row], 16, 47, 157, 16);
                    auto words = _mm_packs_epi32(yy, yy);
                    auto bytes = _mm_cvtsi128_si32(_mm_packus_epi16(words, words));
                    std::memcpy(output.data() + at, &bytes, 4);
                }
                brSums[half] = pairSums(br[0], br[1]);
                greenSums[half] = pairSums(green[0], green[1]);
            }
            auto br = averages(brSums[0], brSums[1]), green = averages(greenSums[0], greenSums[1]);
            auto u = dot(br, green, 112, -26, -87, 128), v = dot(br, green, -10, 112, -102, 128);
            auto uv = _mm_unpacklo_epi16(_mm_packs_epi32(u, u), _mm_packs_epi32(v, v));
            auto destination = output.data() + size_t(w) * h + size_t(y / 2) * w + x;
            _mm_storel_epi64(reinterpret_cast<__m128i *>(destination), _mm_packus_epi16(uv, uv));
        }
#endif
        for (; x < w; x += 2) {
            int rs = 0, gs = 0, bs = 0;
            for (uint32_t dy = 0; dy < 2; ++dy)
                for (uint32_t dx = 0; dx < 2; ++dx) {
                    const auto p = &frame.bgra[(size_t(y + dy) * w + x + dx) * 4];
                    int b = p[0], g = p[1], r = p[2];
                    output[size_t(y + dy) * w + x + dx] =
                        limit(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
                    rs += r;
                    gs += g;
                    bs += b;
                }
            int r = (rs + 2) / 4, g = (gs + 2) / 4, b = (bs + 2) / 4;
            size_t uv = size_t(w) * h + size_t(y / 2) * w + x;
            output[uv] = limit(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
            output[uv + 1] = limit(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
        }
    }
}
inline std::vector<uint8_t> toNV12(const Frame &frame) {
    std::vector<uint8_t> output;
    toNV12(frame, output);
    return output;
}
// Relate a device's stream position to system QPC. A temporarily missing
// driver timestamp must not move subsequent samples to their delivery time.
class CaptureClock {
    int64_t anchorQpc_ = 0, anchorPosition_ = -1;
  public:
    int64_t resolve(int64_t deviceQpc, int64_t position, int64_t now, int64_t fallback) {
        constexpr int64_t maxAge = 30000000;
        if (deviceQpc > anchorQpc_ && deviceQpc <= now && now - deviceQpc < maxAge) {
            anchorQpc_ = deviceQpc;
            anchorPosition_ = position;
            return deviceQpc;
        }
        if (anchorPosition_ >= 0 && position > anchorPosition_) {
            const auto advance = position - anchorPosition_;
            if (now >= anchorQpc_ && advance <= now - anchorQpc_) {
                const auto estimated = anchorQpc_ + advance;
                if (now - estimated < maxAge) return estimated;
            }
        }
        return fallback;
    }
};
inline int64_t nearestVideoTick(int64_t time) { return (time * 30 + 5000000) / 10000000; }
class CameraFrameClock {
    int64_t lastTime_ = -1, lastTick_ = 0;
  public:
    int64_t tick(int64_t captureTime) {
        if (captureTime == lastTime_) return lastTick_;
        auto index = nearestVideoTick(captureTime);
        auto interval = captureTime - lastTime_;
        // At 30 Hz a few ms of device jitter around a rounding boundary can
        // otherwise duplicate one image and discard the next. Preserve cadence
        // only within 3/4 of a frame of the absolute audio clock (no drift).
        if (lastTime_ >= 0 && interval >= 240000 && interval <= 430000 &&
            std::abs((lastTick_ + 1) * 10000000 - captureTime * 30) <= 7500000)
            index = lastTick_ + 1;
        lastTime_ = captureTime;
        return lastTick_ = index;
    }
};
class Timeline {
  public:
    // Both capture pipelines can deliver a frame after Pause, Resume or Stop.
    static constexpr int64_t deliveryWindow = 2500000;
    struct Segment {
        int64_t begin = 0, end = INT64_MAX, offset = 0;
        int64_t time(int64_t qpc) const { return offset + (std::clamp(qpc, begin, end) - begin); }
    };
  private:
    Segment current_;
    std::vector<Segment> recent_;
  public:
    void start(int64_t now) {
        current_ = {now, INT64_MAX, 0};
        recent_.clear();
    }
    void pause(int64_t now) {
        if (!paused()) current_.end = now;
    }
    void resume(int64_t now) {
        if (!paused()) return;
        recent_.push_back(current_);
        std::erase_if(recent_, [now](const Segment &s) { return s.end < now - deliveryWindow; });
        current_ = {now, INT64_MAX, current_.time(now)};
    }
    bool paused() const { return current_.end != INT64_MAX; }
    bool drained(int64_t now) const { return paused() && now - current_.end >= deliveryWindow; }
    int64_t time(int64_t qpc) const {
        if (qpc >= current_.begin) return current_.time(qpc);
        for (auto it = recent_.rbegin(); it != recent_.rend(); ++it)
            if (qpc >= it->begin) return it->time(qpc);
        return recent_.empty() ? current_.offset : recent_.front().offset;
    }
    // Visit the active pieces of [begin, end) in capture order. A single
    // hardware audio packet can span both sides of a short pause.
    template<class F> void during(int64_t begin, int64_t end, F visit) const {
        if (begin < current_.begin)
            for (const auto &s : recent_)
                if (begin < s.end && end > s.begin) visit(s);
        if (begin < current_.end && end > current_.begin) visit(current_);
    }
};
} // namespace youcam
