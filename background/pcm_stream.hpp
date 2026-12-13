#pragma once
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace netease::playback {
/* Bounded handoff from a network decoder to the sole audio worker. Exact
 * rational linear interpolation (147/160 for 44.1 kHz, 1/1 for 48 kHz) retains
 * phase across packets without floating-point drift or heap allocation. */
class PcmStream {
  public:
    static constexpr size_t Capacity = 24000;
    bool open(uint32_t rate) {
        if (rate != 44100 && rate != 48000) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        rate_ = rate; active_ = true; paused_ = false;
        clear_locked();
        return true;
    }
    void close() { std::lock_guard<std::mutex> lock(mutex_); active_ = false; clear_locked(); }
    bool active() const { std::lock_guard<std::mutex> lock(mutex_); return active_; }
    void flush() { std::lock_guard<std::mutex> lock(mutex_); clear_locked(); }
    void pause(bool paused) { std::lock_guard<std::mutex> lock(mutex_); paused_ = paused; clear_locked(); }
    bool push(const int16_t *stereo, size_t frames) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || !stereo || frames > Capacity) return false;
        if (paused_) return true;
        if (frames > Capacity - count_) return false;
        size_t tail = head_ + count_;
        if (tail >= Capacity) tail -= Capacity;
        const size_t first = std::min(frames, Capacity - tail);
        std::memcpy(&samples_[tail * 2], stereo, first * 2 * sizeof(int16_t));
        if (frames > first)
            std::memcpy(samples_.data(), stereo + first * 2, (frames - first) * 2 * sizeof(int16_t));
        count_ += frames;
        return true;
    }
    size_t render(int16_t *output, size_t limit, float gain, bool completeBlock = false) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || paused_ || !limit) return 0;
        const int16_t *ring = samples_.data();
        if (rate_ == 48000) {
            if (completeBlock && count_ < limit + 1) return 0;
            const size_t produced = std::min(limit, count_ >= 2 ? count_ - 1 : 0);
            if (!produced) return 0;
            const int64_t g = static_cast<int64_t>(std::llround(static_cast<double>(gain) * 65536.0));
            const bool unity = (g == 65536);
            size_t done = 0;
            while (done < produced) {
                const size_t chunk = std::min(produced - done, Capacity - head_);
                const int16_t *src = ring + head_ * 2;
                int16_t *dst = output + done * 2;
                if (unity) {
                    std::memcpy(dst, src, chunk * 2 * sizeof(int16_t));
                } else {
                    for (size_t i = 0, n = chunk * 2; i < n; ++i) {
                        const int64_t s = (static_cast<int64_t>(src[i]) * g + 32768) >> 16;
                        dst[i] = static_cast<int16_t>(std::clamp<int64_t>(s, -32768, 32767));
                    }
                }
                head_ += chunk;
                if (head_ == Capacity) head_ = 0;
                done += chunk;
            }
            count_ -= produced;
            return produced;
        }
        // Exact rational 44100/48000 = 147/160.
        constexpr uint32_t kNum = 147, kDen = 160;
        if (completeBlock && count_ < (static_cast<uint64_t>(phase_) + uint64_t(limit - 1) * kNum) / kDen + 2)
            return 0;
        const int64_t gScale = static_cast<int64_t>(std::llround(static_cast<double>(gain) * (16777216.0 / kDen)));
        size_t head = head_, count = count_, produced = 0;
        uint32_t phase = phase_;
        auto step = [&](size_t next) {
            const int32_t a0 = ring[head * 2], a1 = ring[head * 2 + 1];
            const int32_t b0 = ring[next * 2], b1 = ring[next * 2 + 1];
            const int32_t p = static_cast<int32_t>(phase);
            const int64_t s0 = ((int64_t(a0) * kDen + int64_t(b0 - a0) * p) * gScale + (1LL << 23)) >> 24;
            const int64_t s1 = ((int64_t(a1) * kDen + int64_t(b1 - a1) * p) * gScale + (1LL << 23)) >> 24;
            output[produced * 2] = static_cast<int16_t>(std::clamp<int64_t>(s0, -32768, 32767));
            output[produced * 2 + 1] = static_cast<int16_t>(std::clamp<int64_t>(s1, -32768, 32767));
            ++produced;
            phase += kNum;
            if (phase >= kDen) { phase -= kDen; head = next; --count; }
        };
        while (produced < limit && count >= 2) {
            if (head + 1 < Capacity) {
                const size_t safe = std::min({limit - produced, count - 1, Capacity - 1 - head});
                for (size_t i = 0; i < safe; ++i) step(head + 1);
            } else {
                step(0);
            }
        }
        head_ = head; count_ = count; phase_ = phase;
        return produced;
    }

  private:
    void clear_locked() { head_ = count_ = 0; phase_ = 0; }
    mutable std::mutex mutex_;
    std::array<int16_t, Capacity * 2> samples_{};
    size_t head_ = 0, count_ = 0;
    uint32_t rate_ = 44100, phase_ = 0;
    bool active_ = false, paused_ = false;
};
} // namespace netease::playback
